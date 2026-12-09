package job

import (
	"bytes"
	"encoding/binary"
	"errors"
	"os"
	"strings"
	"testing"
)

// makeGLB assembles a GLB with one JSON chunk around jsonDoc.
func makeGLB(t *testing.T, jsonDoc string) []byte {
	t.Helper()
	payload := []byte(jsonDoc)
	for len(payload)%4 != 0 {
		payload = append(payload, ' ')
	}
	var buf bytes.Buffer
	buf.WriteString("glTF")
	_ = binary.Write(&buf, binary.LittleEndian, uint32(2))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(12+8+len(payload)))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(len(payload)))
	buf.WriteString("JSON")
	buf.Write(payload)
	return buf.Bytes()
}

// TestScanGLBOversizedChunkRejected pins the allocation bound: a 24 byte file
// whose JSON chunk declares 4 GiB used to be allocated before a single byte of
// it was read, so one upload could take the GUI process down.
func TestScanGLBOversizedChunkRejected(t *testing.T) {
	ws, err := NewWorkspace()
	if err != nil {
		t.Fatalf("workspace: %v", err)
	}
	t.Cleanup(func() { _ = ws.Close() })

	glb := make([]byte, 24)
	copy(glb[0:4], "glTF")
	binary.LittleEndian.PutUint32(glb[4:8], 2)
	binary.LittleEndian.PutUint32(glb[8:12], 24)
	binary.LittleEndian.PutUint32(glb[12:16], 0xFFFFFFFF) // declared JSON chunk length
	copy(glb[16:20], "JSON")
	copy(glb[20:24], "{}\x00\x00")

	in, err := ws.Save("bad.glb", bytes.NewReader(glb))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	if in.Vertices != 0 || in.Faces != 0 || in.Triangles != 0 {
		t.Fatalf("oversized chunk counted v=%d f=%d t=%d, want 0/0/0", in.Vertices, in.Faces, in.Triangles)
	}
}

// TestScanGLBMissingPositionNotCounted pins the comma-ok lookup: a primitive
// without POSITION used to read accessor 0's count and report vertices the
// mesh does not have.
func TestScanGLBMissingPositionNotCounted(t *testing.T) {
	ws, err := NewWorkspace()
	if err != nil {
		t.Fatalf("workspace: %v", err)
	}
	t.Cleanup(func() { _ = ws.Close() })

	doc := `{"accessors":[{"count":42}],"meshes":[{"primitives":[{"attributes":{"NORMAL":0}}]}]}`
	in, err := ws.Save("nopos.glb", bytes.NewReader(makeGLB(t, doc)))
	if err != nil {
		t.Fatalf("save: %v", err)
	}
	if in.Vertices != 0 {
		t.Fatalf("vertices = %d, want 0 for a primitive without POSITION", in.Vertices)
	}
}

// TestWorkspaceUploadRetentionAndPinning pins the retention cap: uploads stay
// bounded, the oldest goes first, and a pinned upload survives until the job
// reading it has finished.
func TestWorkspaceUploadRetentionAndPinning(t *testing.T) {
	ws, err := NewWorkspace()
	if err != nil {
		t.Fatalf("workspace: %v", err)
	}
	t.Cleanup(func() { _ = ws.Close() })

	save := func(name string) *Input {
		t.Helper()
		in, err := ws.Save(name, strings.NewReader(tinyOBJ))
		if err != nil {
			t.Fatalf("save %s: %v", name, err)
		}
		return in
	}
	gone := func(in *Input) {
		t.Helper()
		if _, ok := ws.Get(in.ID); ok {
			t.Fatalf("%s is still registered after eviction", in.Name)
		}
		if _, err := os.Stat(in.Path); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("%s file stat error = %v, want os.ErrNotExist", in.Name, err)
		}
	}
	present := func(in *Input) {
		t.Helper()
		if _, ok := ws.Get(in.ID); !ok {
			t.Fatalf("%s was evicted but should still be registered", in.Name)
		}
		if _, err := os.Stat(in.Path); err != nil {
			t.Fatalf("%s file: %v", in.Name, err)
		}
	}

	ws.SetUploadLimits(2, 1<<30)
	in1, in2, in3 := save("in1.obj"), save("in2.obj"), save("in3.obj")
	gone(in1)
	present(in2)
	present(in3)

	// A pinned upload is not a candidate, so the next oldest goes instead.
	ws.Pin(in2.ID)
	in4 := save("in4.obj")
	present(in2)
	gone(in3)
	present(in4)

	// Unpinned again, it is the oldest and therefore the next victim.
	ws.Unpin(in2.ID)
	in5 := save("in5.obj")
	gone(in2)
	present(in4)
	present(in5)

	// The byte cap evicts too: the limit holds one sample, so the older upload
	// of the retained pair goes now and the survivor goes on the next save.
	one := int64(len(tinyOBJ))
	ws.SetUploadLimits(10, one)
	gone(in4)
	present(in5)
	in6 := save("in6.obj")
	gone(in5)
	present(in6)
}
