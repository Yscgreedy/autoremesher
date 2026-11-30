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
	{name: "modelType", flag: "--model-type", kind: kindEnum, def: ModelOrganic,
		values: []string{ModelOrganic, ModelHardSurface}},
	{name: "threads", flag: "--threads", kind: kindInt, def: "0", min: 0, max: 256},
	{name: "deviation", flag: "--deviation", kind: kindBool, def: "true",
		cliDiffers: "the panel shows mean/p95/max by default; the CLI leaves it opt-in so a script's output does not grow a block it did not ask for"},
	{name: "exactTargetQuads", flag: "--exact-target-quads", kind: kindBool, def: "true",
		offFlag: "--legacy-target-quads"},
	{name: "weldPatches", flag: "--weld-patches", kind: kindBool, def: "false"},
	{name: "legacyHoles", flag: "--legacy-holes", kind: kindBool, def: "false"},
	{name: "projectedCaps", flag: "--projected-caps", kind: kindBool, def: "false"},
	{name: "localRemesh", flag: "--local-remesh", kind: kindBool, def: "false"},
	{name: "transferSkin", flag: "--transfer-skin", kind: kindBool, def: "true",
		offFlag: "--no-transfer-skin"},
	{name: "uvPackByMaterial", flag: "--uv-pack-by-material", kind: kindBool, def: "false"},
	{name: "uvPaddingPx", flag: "--uv-padding-px", kind: kindFloat, def: "0", min: 0, max: 64},
	{name: "uvRelax", flag: "--uv-relax", kind: kindInt, def: "0", min: 0, max: 64},
	{name: "bakeRes", flag: "--bake-res", kind: kindEnum, def: "2048",
		values: []string{"512", "1024", "1536", "2048", "4096"}},
	{name: "bakeTextures", flag: "--bake-textures", kind: kindBool, def: "false"},
	{name: "bakeNormal", flag: "--bake-normal", kind: kindBool, def: "false"},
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
		if text != "" {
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
		}
	}
	return nil
}

// Args builds the CLI argv (without argv[0]) for a validated parameter set.
//
// Numbers and enums are always passed; a bool is passed only when it is on, which
// is what every one of them wants: there is no --no- form for these, so the absent
// flag is the off state.  The order is the table's order, split so the switches come
// last, which is the order the page's own range of flags has always used.
func (p Params) Args(inputPath, outputPath string) []string {
	args := []string{
		"--input", inputPath,
		"--output", outputPath,
		"--json",
		"--verbose",
	}
	for _, k := range knobs {
		if k.flag == "" || k.kind == kindBool {
			continue
		}
		args = append(args, k.flag, p[k.name])
	}
	for _, k := range knobs {
		if k.kind != kindBool {
			continue
		}
		if p[k.name] == "true" {
			args = append(args, k.flag)
		} else if k.offFlag != "" {
			args = append(args, k.offFlag)
		}
	}
	return args
}
