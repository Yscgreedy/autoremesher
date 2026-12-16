package job

import (
	"bufio"
	"bytes"
	"crypto/rand"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"os"
	"path/filepath"
	"strings"
	"sync"
)

// Input describes one uploaded model inside the session workspace.
type Input struct {
	ID        string `json:"id"`
	Name      string `json:"name"`
	Path      string `json:"path"`
	Size      int64  `json:"size"`
	Vertices  int    `json:"vertices"`
	Faces     int    `json:"faces"`
	Triangles int    `json:"triangles"`
}

// DefaultMaxUploads and DefaultMaxUploadBytes cap what one session keeps on
// disk: without them every file the user dragged in would accumulate until
// Close, and a long-lived browser tab would grow the temp directory unbounded.
const (
	DefaultMaxUploads           = 32
	DefaultMaxUploadBytes int64 = 2 << 30
)

// Workspace is the per-session scratch directory holding uploads and outputs.
type Workspace struct {
	dir        string
	mu         sync.Mutex
	inputs     map[string]*Input
	order      []string // upload ids in save order, used by the retention cap
	totalBytes int64
	maxUploads int
	maxBytes   int64
	pinned     map[string]int // input id -> live Pin calls
}

// NewWorkspace creates a private temp directory and removes it on Close.
func NewWorkspace() (*Workspace, error) {
	dir, err := os.MkdirTemp("", "autoremesher-gui-")
	if err != nil {
		return nil, fmt.Errorf("create workspace: %w", err)
	}
	return &Workspace{
		dir:        dir,
		inputs:     map[string]*Input{},
		maxUploads: DefaultMaxUploads,
		maxBytes:   DefaultMaxUploadBytes,
		pinned:     map[string]int{},
	}, nil
}

// SetUploadLimits changes the retention cap and prunes immediately. A value
// <= 0 restores the default for that dimension.
func (w *Workspace) SetUploadLimits(maxUploads int, maxBytes int64) {
	if maxUploads <= 0 {
		maxUploads = DefaultMaxUploads
	}
	if maxBytes <= 0 {
		maxBytes = DefaultMaxUploadBytes
	}
	w.mu.Lock()
	w.maxUploads = maxUploads
	w.maxBytes = maxBytes
	victims := w.pruneLocked("")
	w.mu.Unlock()
	// Freeing a file touches the filesystem, so it happens outside the lock.
	for _, p := range victims {
		removeUploadFile(p)
	}
}

// removeUploadFile unlinks one evicted upload. A file another cleanup path
// already removed is fine; any other error is logged because the retention
// table has already dropped the entry and cannot report it.
func removeUploadFile(path string) {
	if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
		log.Printf("autoremesher-gui: remove upload %s: %v", path, err)
	}
}

// Pin marks an upload as in use so the retention cap cannot evict it while a
// job reads it. Pins nest, and every Pin needs a matching Unpin.
func (w *Workspace) Pin(id string) {
	w.mu.Lock()
	if w.pinned == nil {
		w.pinned = map[string]int{}
	}
	w.pinned[id]++
	w.mu.Unlock()
}

// Unpin releases one Pin of an upload.
func (w *Workspace) Unpin(id string) {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.pinned[id] <= 1 {
		delete(w.pinned, id)
		return
	}
	w.pinned[id]--
}

// pruneLocked evicts the oldest unpinned uploads until the retained count and
// byte total fit the caps, and returns the paths to delete. keepID is the
// upload being saved right now, which must survive its own cap check. The
// caller holds w.mu and runs os.Remove after unlocking.
func (w *Workspace) pruneLocked(keepID string) []string {
	var victims []string
	for len(w.order) > w.maxUploads || w.totalBytes > w.maxBytes {
		idx := -1
		for i, id := range w.order {
			if id != keepID && w.pinned[id] == 0 {
				idx = i
				break
			}
		}
		if idx < 0 {
			break // every retained upload is pinned or is the new one
		}
		id := w.order[idx]
		w.order = append(w.order[:idx], w.order[idx+1:]...)
		if in := w.inputs[id]; in != nil {
			w.totalBytes -= in.Size
			delete(w.inputs, id)
			victims = append(victims, in.Path)
		}
	}
	return victims
}

// Dir returns the workspace root.
func (w *Workspace) Dir() string { return w.dir }

// NewID returns a hex identifier.
func NewID() string {
	var b [8]byte
	if _, err := rand.Read(b[:]); err != nil {
		return fmt.Sprintf("%d", os.Getpid())
	}
	return hex.EncodeToString(b[:])
}

// Save stores an uploaded model and parses its OBJ header counts.
func (w *Workspace) Save(name string, r io.Reader) (*Input, error) {
	id := NewID()
	clean := sanitizeName(name)
	path := filepath.Join(w.dir, id+"-"+clean)
	f, err := os.Create(path)
	if err != nil {
		return nil, fmt.Errorf("store upload: %w", err)
	}
	n, copyErr := io.Copy(f, r)
	closeErr := f.Close()
	if copyErr != nil {
		os.Remove(path)
		return nil, fmt.Errorf("store upload: %w", copyErr)
	}
	if closeErr != nil {
		os.Remove(path)
		return nil, fmt.Errorf("store upload: %w", closeErr)
	}
	var verts, faces, tris int
	if strings.EqualFold(filepath.Ext(clean), ".glb") {
		verts, faces, tris = scanGLB(path)
	} else {
		verts, faces, tris = scanOBJ(path)
	}
	in := &Input{ID: id, Name: clean, Path: path, Size: n, Vertices: verts, Faces: faces, Triangles: tris}
	w.mu.Lock()
	w.inputs[id] = in
	w.order = append(w.order, id)
	w.totalBytes += n
	victims := w.pruneLocked(id)
	w.mu.Unlock()
	// The unlink happens outside the lock, like every other eviction path.
	for _, p := range victims {
		removeUploadFile(p)
	}
	return in, nil
}

// Get looks up a previously stored input.
func (w *Workspace) Get(id string) (*Input, bool) {
	w.mu.Lock()
	defer w.mu.Unlock()
	in, ok := w.inputs[id]
	return in, ok
}

// OutputTempSuffix is the sidecar the CLI writes next to the result and then
// renames into place (writeObj in src/cli/cli_mesh_io.cpp appends ".tmp" to the
// target path). It lives here as one constant so the cleanup below cannot drift
// from the writer.
const OutputTempSuffix = ".tmp"

// OutputPath returns the result path for a job.
func (w *Workspace) OutputPath(jobID string) string {
	return filepath.Join(w.dir, "out-"+jobID+".obj")
}

// DiagnosticPath returns the heatmap sidecar path for a job.
//
// The CLI names sidecars after the result file it wrote (<stem>_diag.json next to
// <stem>.obj), so this has to follow OutputPath rather than invent a name: a
// second spelling here would serve a file the CLI never creates.
func (w *Workspace) DiagnosticPath(jobID string) string {
	out := w.OutputPath(jobID)
	return strings.TrimSuffix(out, filepath.Ext(out)) + "_diag.json"
}

// TempPath returns the in-progress path the CLI writes beside the result.
func (w *Workspace) TempPath(jobID string) string {
	return w.OutputPath(jobID) + OutputTempSuffix
}

// RemoveOutput deletes the result OBJ of one job and the temp sidecar a killed
// run may have left behind. It is the workspace-side cleanup used when a job is
// evicted or when a run ends cancelled/failed; a missing file is not an error.
func (w *Workspace) RemoveOutput(jobID string) error {
	// The heatmap sidecars go with the result they describe: a stale _diag.json
	// next to a re-run's new OBJ would draw the previous layer's numbers over the
	// new mesh.
	paths := []string{w.OutputPath(jobID), w.TempPath(jobID), w.DiagnosticPath(jobID)}
	stem := strings.TrimSuffix(w.DiagnosticPath(jobID), ".json")
	for _, layer := range []string{"deviation", "uv-stretch", "valence"} {
		paths = append(paths, stem+"_"+layer+".glb")
	}
	for _, path := range paths {
		if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
			return fmt.Errorf("remove output: %w", err)
		}
	}
	return nil
}

// Close removes the workspace tree.
func (w *Workspace) Close() error {
	return os.RemoveAll(w.dir)
}

func sanitizeName(name string) string {
	name = filepath.Base(strings.TrimSpace(name))
	name = strings.Map(func(r rune) rune {
		switch {
		case r == 0:
			return -1
		case r < 32, r == 127, r == 34, r == 92, r == 47, r == 58, r == 42, r == 63, r == 60, r == 62, r == 124:
			return '_'
		}
		return r
	}, name)
	name = strings.TrimSpace(name)
	if name == "" || name == "." || name == ".." {
		name = "model.obj"
	}
	if len(name) > 100 {
		name = name[len(name)-100:]
	}
	return name
}

// maxGLBJSONChunkBytes bounds the JSON chunk scanGLB is willing to allocate.
// The chunk length is attacker controlled, so without a cap a 24 byte file
// could ask for a 4 GiB allocation.
const maxGLBJSONChunkBytes int64 = 64 << 20

// scanGLB counts POSITION vertices and index triangles from the JSON chunk of
// a GLB.  A GLB is binary, so the OBJ header pass above cannot see it; showing
// "0 v" for an accepted upload read as a failed file.
func scanGLB(path string) (vertices, faces, triangles int) {
	f, err := os.Open(path)
	if err != nil {
		return 0, 0, 0
	}
	// Read-only handle. Close can only fail by leaving cleanup to the OS, so log
	// the failure while keeping the scan's 0,0,0 error convention.
	defer func() {
		if err := f.Close(); err != nil {
			log.Printf("autoremesher-gui: close %s: %v", path, err)
		}
	}()
	st, err := f.Stat()
	if err != nil {
		return 0, 0, 0
	}
	fileSize := st.Size()
	header := make([]byte, 12)
	if _, err := io.ReadFull(f, header); err != nil {
		return 0, 0, 0
	}
	if string(header[0:4]) != "glTF" {
		return 0, 0, 0
	}
	pos := int64(12)
	for {
		chunk := make([]byte, 8)
		if _, err := io.ReadFull(f, chunk); err != nil {
			return 0, 0, 0
		}
		pos += 8
		size := int64(binary.LittleEndian.Uint32(chunk[0:4]))
		kind := string(chunk[4:8])
		// A length that cannot fit the rest of the file is corrupt, and the
		// check also keeps the allocation below inside the real file size.
		if size < 0 || size > fileSize-pos {
			return 0, 0, 0
		}
		if kind != "JSON" {
			if _, err := f.Seek(size, io.SeekCurrent); err != nil {
				return 0, 0, 0
			}
			pos += size
			continue
		}
		if size > maxGLBJSONChunkBytes {
			return 0, 0, 0
		}
		payload := make([]byte, int(size))
		if _, err := io.ReadFull(f, payload); err != nil {
			return 0, 0, 0
		}
		var document struct {
			Accessors []struct {
				Count int `json:"count"`
			} `json:"accessors"`
			Meshes []struct {
				Primitives []struct {
					Attributes map[string]int `json:"attributes"`
					Indices    *int           `json:"indices"`
				} `json:"primitives"`
			} `json:"meshes"`
		}
		if json.Unmarshal(bytes.TrimRight(payload, " \x00"), &document) != nil {
			return 0, 0, 0
		}
		count := func(index int) int {
			if index >= 0 && index < len(document.Accessors) {
				return document.Accessors[index].Count
			}
			return 0
		}
		for _, mesh := range document.Meshes {
			for _, primitive := range mesh.Primitives {
				// A mesh without POSITION has no vertices to count; the map
				// lookup must not hand accessor 0 to count() instead.
				var vertexCount int
				if posIdx, ok := primitive.Attributes["POSITION"]; ok {
					vertexCount = count(posIdx)
				}
				vertices += vertexCount
				if primitive.Indices != nil {
					triangles += count(*primitive.Indices) / 3
				} else {
					triangles += vertexCount / 3
				}
			}
		}
		faces = triangles
		return vertices, faces, triangles
	}
}

// scanOBJ counts vertices and triangles in an OBJ file (header pass only).
func scanOBJ(path string) (vertices, faces, triangles int) {
	f, err := os.Open(path)
	if err != nil {
		return 0, 0, 0
	}
	// Read-only handle. Log a close failure without changing the OBJ count
	// fallback of 0,0,0 on an unreadable upload.
	defer func() {
		if err := f.Close(); err != nil {
			log.Printf("autoremesher-gui: close %s: %v", path, err)
		}
	}()
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 0, 64*1024), 1<<20)
	for sc.Scan() {
		line := sc.Text()
		if line == "" {
			continue
		}
		switch {
		case strings.HasPrefix(line, "v "):
			vertices++
		case strings.HasPrefix(line, "f "):
			faces++
			n := len(strings.Fields(line)) - 1
			if n >= 3 {
				triangles += n - 2
			}
		}
	}
	return vertices, faces, triangles
}
