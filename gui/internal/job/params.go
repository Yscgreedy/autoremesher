package job

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"strconv"
	"strings"
)

// Model types understood by the CLI (docs/cli-protocol.md).
const (
	ModelOrganic     = "organic"
	ModelHardSurface = "hard-surface"
)

// kind is how a knob's value is decoded, range-checked and written back as a flag.
type kind int

const (
	kindInt kind = iota
	kindFloat
	kindBool
	kindEnum
	kindString
)

// knob is one parameter the web UI can set.
//
// This table is the only list of them.  It used to be five: a struct with json
// tags, a pointer-per-field wire struct to tell "absent" from "zero", a defaults
// literal, a block of range checks, and an if-chain in Args().  Adding a knob to
// some of the five compiled and shipped -- which is how the deviation switch came
// to post a value the decoder never read.  knobs_test.go now cross-checks this
// table against the CLI contract and against the page, so the copies that remain
// (index.html, docs/cli-contract.json) cannot drift silently.
//
// def is the value the server starts from.  It is also what the page shows, except
// where cliDiffers says why not.
type knob struct {
	name   string  // data-param in the page, key in the request body
	flag   string  // the CLI flag it becomes; empty for a body-only field
	kind   kind    // how to decode, check and re-emit it
	def    string  // the server's default, in the spelling the flag takes
	min    float64 // numeric range, enforced server side; ignored otherwise
	max    float64
	values []string // enum members, when kind == kindEnum
	// offFlag is how a bool whose CLI default is *true* is turned off.  Omission
	// cannot express it: the flag is positive, so "not passed" means "left at the
	// CLI's default", which is on.  Without this the page's checkbox worked in one
	// direction only -- unchecking "Exact target quads" sent nothing and the run
	// stayed exact.
	offFlag string
	// omitOnFlag omits the positive flag when a bool's CLI default is already true,
	// avoiding deprecated positive-alias warnings while keeping offFlag when false.
	omitOnFlag bool
	// omitIfDefault skips emitting a non-bool knob when its value equals def.
	omitIfDefault bool
	// enabledBy gates emission on another knob being active (!= "", "false", "off").
	enabledBy string
	// cliDiffers, when set, explains why this knob's default is not the CLI flag's
	// own default.  The contract test allows the difference only with a reason here.
	cliDiffers string
}

var knobs = []knob{
	{name: "inputId", kind: kindEnum}, // no flag: the server turns it into --input PATH
	{name: "targetQuads", flag: "--target-quads", kind: kindInt, def: "20000", min: 100, max: 2000000},
	{name: "adaptivity", flag: "--adaptivity", kind: kindFloat, def: "0.5", min: 0, max: 1},
	{name: "anisotropy", flag: "--anisotropy", kind: kindFloat, def: "0", min: 0, max: 1},
	{name: "sharpEdge", flag: "--sharp-edge", kind: kindFloat, def: "60", min: 0, max: 180},
	{name: "smoothNormal", flag: "--smooth-normal", kind: kindFloat, def: "0", min: 0, max: 180},
	{name: "edgeScaling", flag: "--edge-scaling", kind: kindFloat, def: "1", min: 0.01, max: 100},
	{name: "keepIslandFraction", flag: "--keep-island-fraction", kind: kindFloat, def: "0", min: 0, max: 1},
	{name: "modelType", flag: "--preset", kind: kindEnum, def: ModelOrganic,
		values: []string{ModelOrganic, ModelHardSurface}},
	{name: "symmetry", flag: "--symmetry", kind: kindEnum, def: "off",
		values: []string{"off", "x", "y", "z"}, omitIfDefault: true},
	{name: "symmetryMode", flag: "--symmetry-mode", kind: kindEnum, def: "mirror",
		values: []string{"mirror", "check", "snap", "soft-snap", "pre-mirror"}, enabledBy: "symmetry"},
	{name: "symmetryPlane", flag: "--symmetry-plane", kind: kindFloat, def: "0", min: -1000000, max: 1000000,
		enabledBy: "symmetry", omitIfDefault: true},
	{name: "symmetryTolerance", flag: "--symmetry-tolerance", kind: kindFloat, def: "0.002", min: 0, max: 1,
		enabledBy: "symmetry"},
	{name: "threads", flag: "--threads", kind: kindInt, def: "0", min: 0, max: 256},
	{name: "deviation", flag: "--deviation", kind: kindBool, def: "true",
		cliDiffers: "the panel shows mean/p95/max by default; the CLI leaves it opt-in so a script's output does not grow a block it did not ask for"},
	{name: "exactTargetQuads", flag: "--exact-target-quads", kind: kindBool, def: "true",
		offFlag: "--legacy-target-quads", omitOnFlag: true},
	{name: "weldPatches", flag: "--weld-patches", kind: kindBool, def: "false"},
	{name: "legacyHoles", flag: "--legacy-holes", kind: kindBool, def: "false"},
	{name: "projectedCaps", flag: "--projected-caps", kind: kindBool, def: "false"},
	{name: "localRemesh", flag: "--local-remesh", kind: kindBool, def: "false"},
	{name: "upsampleSmooth", flag: "--upsample-smooth", kind: kindBool, def: "false"},
	{name: "upsampleLevels", flag: "--upsample-levels", kind: kindInt, def: "2", min: 1, max: 4,
		enabledBy: "upsampleSmooth"},
	{name: "upsampleMode", flag: "--upsample-mode", kind: kindEnum, def: "loop",
		values: []string{"loop", "phong"}, enabledBy: "upsampleSmooth"},
	{name: "transferSkin", flag: "--transfer-skin", kind: kindBool, def: "true",
		offFlag: "--no-transfer-skin", omitOnFlag: true},
	{name: "uvPackByMaterial", flag: "--uv-pack-by-material", kind: kindBool, def: "false"},
	{name: "uvPaddingPx", flag: "--uv-padding-px", kind: kindFloat, def: "0", min: 0, max: 64},
	{name: "uvRelax", flag: "--uv-relax", kind: kindInt, def: "0", min: 0, max: 64},
	{name: "bakeRes", flag: "--bake-res", kind: kindEnum, def: "2048",
		values: []string{"512", "1024", "1536", "2048", "4096"}},
	{name: "bakeTextures", flag: "--bake-textures", kind: kindBool, def: "false"},
	{name: "bakeNormal", flag: "--bake-normal", kind: kindBool, def: "false"},
	{name: "bakeOrm", flag: "--bake-orm", kind: kindBool, def: "false"},
	{name: "bakeHeight", flag: "--bake-height", kind: kindBool, def: "false"},
	{name: "bakeId", flag: "--bake-id", kind: kindBool, def: "false"},
	// #107: the diagnostic layers. Both are real knobs rather than CLI-only, because
	// the viewport's layer switch is the whole point of the export: a GUI that could
	// not ask for the heatmap would have a switch with nothing behind it. The
	// palette is listed next to it for the same reason - the legend it draws has to
	// be the ramp the sidecar was coloured with.
	{name: "exportDiagnostic", flag: "--export-diagnostic", kind: kindEnum, def: "none",
		values: []string{"none", "deviation", "uv-stretch", "valence", "all"}, omitIfDefault: true},
	{name: "diagnosticPalette", flag: "--diagnostic-palette", kind: kindEnum, def: "viridis",
		values: []string{"viridis", "turbo"}, enabledBy: "exportDiagnostic"},
	{name: "lods", flag: "--lods", kind: kindString, def: "", omitIfDefault: true},
	{name: "minRemeshFaces", flag: "--min-remesh-faces", kind: kindInt, def: "0", min: 0, max: 100000000},
}

// Params is the payload of POST /api/run: the value of every knob, keyed by name.
//
// A map rather than a struct, because the struct had to be kept in step with the
// wire struct by hand.  Nothing serialises Params back out (Job keeps it private
// and Snapshot does not carry it), so the wire contract is the request body alone.
type Params map[string]string

// DefaultParams returns the values a request that omits a knob gets.
func DefaultParams() Params {
	p := make(Params, len(knobs))
	for _, k := range knobs {
		p[k.name] = k.def
	}
	return p
}

func knobByName(name string) (knob, bool) {
	for _, k := range knobs {
		if k.name == name {
			return k, true
		}
	}
	return knob{}, false
}

// formatNumber is how every numeric knob reaches argv: one spelling for a value
// that came in as 20000, 20000.0 or "2e4".
func formatNumber(v float64) string {
	return strconv.FormatFloat(v, 'g', -1, 64)
}

// knobText normalises one JSON value to the spelling the flag takes.  An empty
// result means "leave the default alone" (null, "", or a missing field).
func knobText(k knob, raw json.RawMessage) (string, error) {
	text := strings.TrimSpace(string(raw))
	if text == "" || text == "null" {
		return "", nil
	}
	if len(text) > 1 && text[0] == '"' {
		var quoted string
		if err := json.Unmarshal(raw, &quoted); err != nil {
			return "", err
		}
		text = strings.TrimSpace(quoted)
	}
	if text == "" {
		return "", nil
	}
	switch k.kind {
	case kindInt, kindFloat:
		value, err := strconv.ParseFloat(text, 64)
		if err != nil {
			return "", fmt.Errorf("%s: expected a number, got %s", k.name, text)
		}
		if k.kind == kindInt {
			// The wire is JSON, where 20000.0 is the same number as 20000; the flag
			// takes an integer, so the truncation the old int fields did implicitly
			// happens here, once, rather than in each field's type.
			return formatNumber(float64(int64(value))), nil
		}
		return formatNumber(value), nil
	case kindBool:
		switch strings.ToLower(strings.Trim(text, "\"")) {
		case "true", "1", "yes", "on":
			return "true", nil
		case "false", "0", "no", "off":
			return "false", nil
		}
		return "", fmt.Errorf("%s: expected a boolean, got %s", k.name, text)
	case kindString:
		return text, nil
	default:
		return strings.ToLower(text), nil
	}
}

// DecodeParams reads a JSON body and applies the defaults for every knob the
// caller omitted.  Unknown keys are ignored: the page may post a field this
// server does not know yet, and that is not a reason to reject a run.
func DecodeParams(r io.Reader) (Params, error) {
	p := DefaultParams()
	dec := json.NewDecoder(io.LimitReader(r, 1<<20))
	raw := map[string]json.RawMessage{}
	if err := dec.Decode(&raw); err != nil {
		return p, fmt.Errorf("invalid JSON body: %w", err)
	}
	for name, value := range raw {
		k, ok := knobByName(name)
		if !ok {
			continue
		}
		text, err := knobText(k, value)
		if err != nil {
			return p, err
		}
		if text != "" || k.kind == kindString {
			p[name] = text
		}
	}
	return p, nil
}

// RangeError reports a numeric parameter outside its accepted range.
type RangeError struct {
	Field string
	Min   float64
	Max   float64
	Value float64
}

func (e *RangeError) Error() string {
	return fmt.Sprintf("%s must be between %g and %g (got %g)", e.Field, e.Min, e.Max, e.Value)
}

// Validate enforces the table's ranges and enum members.  It runs server side
// before a job starts, so a hand-written curl cannot start a run the page could not.
func (p Params) Validate() error {
	if p["inputId"] == "" {
		return errors.New("inputId is required (upload a model first)")
	}
	for _, k := range knobs {
		if k.flag == "" {
			continue
		}
		switch k.kind {
		case kindInt, kindFloat:
			value, err := strconv.ParseFloat(p[k.name], 64)
			if err != nil {
				return fmt.Errorf("%s: expected a number, got %q", k.name, p[k.name])
			}
			if value < k.min || value > k.max {
				return &RangeError{Field: k.name, Min: k.min, Max: k.max, Value: value}
			}
		case kindEnum:
			ok := false
			for _, member := range k.values {
				if p[k.name] == member {
					ok = true
					break
				}
			}
			if !ok {
				return fmt.Errorf("%s must be %s (got %q)", k.name,
					strings.Join(k.values, " or "), p[k.name])
			}
		case kindString:
			if k.name == "lods" {
				if err := validateLodList(p[k.name]); err != nil {
					return err
				}
			}
		}
	}
	return nil
}

func validateLodList(spec string) error {
	spec = strings.TrimSpace(spec)
	if spec == "" {
		return nil
	}
	parts := strings.Split(spec, ",")
	if len(parts) > 16 {
		return fmt.Errorf("lods: at most 16 levels allowed (got %d)", len(parts))
	}
	for _, raw := range parts {
		tok := strings.TrimSpace(raw)
		if tok == "" {
			return fmt.Errorf("lods: empty entry in %q", spec)
		}
		if strings.HasSuffix(tok, "%") {
			pct, err := strconv.ParseFloat(strings.TrimSuffix(tok, "%"), 64)
			if err != nil || !(pct > 0 && pct <= 100) {
				return fmt.Errorf("lods: percentage %q must be in (0, 100]%%", tok)
			}
			continue
		}
		cnt, err := strconv.ParseFloat(tok, 64)
		if err != nil || !(cnt >= 1) {
			return fmt.Errorf("lods: budget %q must be >= 1 or a percentage like 50%%", tok)
		}
	}
	return nil
}

// knobActive reports whether a knob gates the ones it enables.
//
// "off" is how a bool-like enum says disabled (--symmetry off); "none" is the same
// answer for a knob whose enum spells "do nothing" that way (--export-diagnostic
// none, #107). Both are here rather than at each call site so a new gated knob does
// not have to remember which spelling its own enum uses.
func knobActive(p Params, name string) bool {
	v := p[name]
	return v != "" && v != "false" && v != "off" && v != "none"
}

// Args builds the CLI argv (without argv[0]) for a validated parameter set.
//
// Numbers and enums are always passed; a bool is passed only when it is on
// (unless omitOnFlag is set because the CLI default is already true, in which
// case only offFlag is emitted when false).  The order is the table's order,
// split so the switches come last.
func (p Params) Args(inputPath, outputPath string) []string {
	args := []string{
		"--input", inputPath,
		"--output", outputPath,
		"--json",
		"--log-level", "debug",
	}
	for _, k := range knobs {
		if k.flag == "" || k.kind == kindBool {
			continue
		}
		if k.enabledBy != "" && !knobActive(p, k.enabledBy) {
			continue
		}
		if k.omitIfDefault && p[k.name] == k.def {
			continue
		}
		args = append(args, k.flag, p[k.name])
	}
	for _, k := range knobs {
		if k.kind != kindBool {
			continue
		}
		if k.enabledBy != "" && !knobActive(p, k.enabledBy) {
			continue
		}
		if p[k.name] == "true" {
			if !k.omitOnFlag {
				args = append(args, k.flag)
			}
		} else if k.offFlag != "" {
			args = append(args, k.offFlag)
		}
	}
	return args
}
