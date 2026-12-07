package job

import (
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"testing"
)

// Three lists describe the same knobs: this package's table, the CLI contract and
// the page.  Each test below compares two of them, so no pair can move alone --
// which is what used to happen (the deviation switch posted a value nothing read).

type contractFlag struct {
	Kind         string  `json:"kind"`
	DefaultValue *string `json:"defaultValue"`
}

// contractFlags reads docs/cli-contract.json and keys it by long flag name.
func contractFlags(t *testing.T) map[string]contractFlag {
	t.Helper()
	raw, err := os.ReadFile("../../../docs/cli-contract.json")
	if err != nil {
		t.Fatalf("read the CLI contract: %v", err)
	}
	var document struct {
		Flags []struct {
			Flag         string  `json:"flag"`
			Kind         string  `json:"kind"`
			DefaultValue *string `json:"defaultValue"`
		} `json:"flags"`
	}
	if err := json.Unmarshal(raw, &document); err != nil {
		t.Fatalf("parse the CLI contract: %v", err)
	}
	flags := make(map[string]contractFlag, len(document.Flags))
	for _, entry := range document.Flags {
		// "flag" reads like "-i, --input PATH": the long name is the last field.
		parts := strings.Split(entry.Flag, ", ")
		name := strings.Fields(parts[len(parts)-1])[0]
		flags[name] = contractFlag{Kind: entry.Kind, DefaultValue: entry.DefaultValue}
	}
	return flags
}

func contractKindMatches(k knob, contract string) bool {
	switch k.kind {
	case kindInt:
		return contract == "Int"
	case kindFloat:
		return contract == "Double"
	case kindBool:
		return contract == "Bool"
	case kindEnum:
		return contract == "Enum"
	case kindString:
		return contract == "String"
	}
	return false
}

func sameNumber(a, b string) bool {
	first, errA := strconv.ParseFloat(strings.TrimSpace(a), 64)
	second, errB := strconv.ParseFloat(strings.TrimSpace(b), 64)
	return errA == nil && errB == nil && first == second
}

// TestKnobsExistInTheCliContract is the "GUI is a subset of the CLI" assertion:
// a knob the server passes as a flag has to be a flag the binary knows, of the same
// kind, with the same default unless the table says why not.
func TestKnobsExistInTheCliContract(t *testing.T) {
	flags := contractFlags(t)
	for _, k := range knobs {
		if k.flag == "" {
			continue
		}
		entry, ok := flags[k.flag]
		if !ok {
			t.Errorf("%s sends %s, which the CLI contract does not list", k.name, k.flag)
			continue
		}
		if !contractKindMatches(k, entry.Kind) {
			t.Errorf("%s: %s is %s in the CLI, but the table decodes it as kind %d",
				k.name, k.flag, entry.Kind, int(k.kind))
		}
		if k.offFlag != "" {
			off, ok := flags[k.offFlag]
			if !ok {
				t.Errorf("%s: off-flag %s is not a flag the CLI contract lists", k.name, k.offFlag)
			} else if off.Kind != "Bool" {
				t.Errorf("%s: off-flag %s is %s in the CLI, not Bool", k.name, k.offFlag, off.Kind)
			}
		}
		if nil == entry.DefaultValue {
			if k.kind == kindString && k.def == "" {
				continue
			}
			t.Errorf("%s: %s has no documented default", k.name, k.flag)
			continue
		}
		documented := *entry.DefaultValue
		same := documented == k.def
		if k.kind == kindInt || k.kind == kindFloat {
			same = sameNumber(documented, k.def)
		}
		switch {
		case same && k.cliDiffers != "":
			t.Errorf("%s: cliDiffers is set but the defaults agree (%q); remove the excuse", k.name, k.def)
		case !same && k.cliDiffers == "":
			t.Errorf("%s: default %q differs from the CLI's %q without a reason in cliDiffers",
				k.name, k.def, documented)
		}
	}
}

// TestKnobDefaultsMatchThePage keeps index.html honest: it is the one list that
// cannot be generated, so it gets compared instead.
func TestKnobDefaultsMatchThePage(t *testing.T) {
	raw, err := os.ReadFile("../../web/index.html")
	if err != nil {
		t.Fatalf("read the page: %v", err)
	}
	attribute := func(line, name string) string {
		match := regexp.MustCompile(name + `="([^"]*)"`).FindStringSubmatch(line)
		if nil == match {
			return ""
		}
		return match[1]
	}
	rows := map[string]map[string]string{}
	for _, line := range strings.Split(string(raw), "\n") {
		if !strings.Contains(line, "data-param=") {
			continue
		}
		rows[attribute(line, "data-param")] = map[string]string{
			"default": attribute(line, "data-default"),
			"min":     attribute(line, "data-min"),
			"max":     attribute(line, "data-max"),
			"type":    attribute(line, "data-type"),
		}
	}
	for _, k := range knobs {
		if k.flag == "" {
			continue
		}
		row, ok := rows[k.name]
		if !ok {
			t.Errorf("%s is in the table but the page has no row for it", k.name)
			continue
		}
		if row["default"] != k.def {
			t.Errorf("%s: page default %q, table default %q", k.name, row["default"], k.def)
		}
		// The control the page draws has to be able to express the value: a bool
		// rendered as a slider posts a number, and a number rendered as a checkbox
		// posts true.
		switch k.kind {
		case kindBool:
			if row["type"] != "bool" {
				t.Errorf("%s: page renders %q, table says bool", k.name, row["type"])
			}
		case kindEnum:
			if row["type"] != "select" {
				t.Errorf("%s: page renders %q, table says enum", k.name, row["type"])
			}
		case kindInt, kindFloat:
			if row["type"] != "int" && row["type"] != "float" && row["type"] != "range" && row["type"] != "log" {
				t.Errorf("%s: page renders %q, table says numeric", k.name, row["type"])
			}
		case kindString:
			if row["type"] != "text" {
				t.Errorf("%s: page renders %q, table says string", k.name, row["type"])
			}
		}
		if k.kind != kindInt && k.kind != kindFloat {
			continue
		}
		if row["min"] != "" && !sameNumber(row["min"], fmt.Sprintf("%g", k.min)) {
			t.Errorf("%s: page min %q, table min %g", k.name, row["min"], k.min)
		}
		if row["max"] != "" && !sameNumber(row["max"], fmt.Sprintf("%g", k.max)) {
			t.Errorf("%s: page max %q, table max %g", k.name, row["max"], k.max)
		}
	}
	for name := range rows {
		if _, ok := knobByName(name); !ok {
			t.Errorf("the page has a row for %q that the server would ignore", name)
		}
	}
}

// The regression that started this: an unchecked "Measure deviation" box has to
// reach argv, both ways.
func TestDecodeParamsHonoursDeviation(t *testing.T) {
	off, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj","deviation":false}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if off["deviation"] != "false" {
		t.Fatalf("deviation:false was ignored: %q", off["deviation"])
	}
	if args := strings.Join(off.Args("in.obj", "out.obj"), " "); strings.Contains(args, "--deviation") {
		t.Fatalf("deviation:false still emits --deviation: %s", args)
	}

	on, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj"}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if on["deviation"] != "true" {
		t.Fatalf("omitting deviation must keep the panel's default: %q", on["deviation"])
	}
	if args := strings.Join(on.Args("in.obj", "out.obj"), " "); !strings.Contains(args, "--deviation") {
		t.Fatalf("default run lost --deviation: %s", args)
	}
}

// A bool whose CLI default is true cannot be turned off by omission: the positive
// flag is on unless it is contradicted, so unchecking the box used to send nothing
// and the run stayed exact.  The table carries the off-flag, and this is the case
// that keeps it reachable.
func TestExactTargetQuadsCanBeTurnedOff(t *testing.T) {
	off, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj","exactTargetQuads":false}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	args := strings.Join(off.Args("in.obj", "out.obj"), " ")
	if strings.Contains(args, "--exact-target-quads") {
		t.Fatalf("unchecked exact-target still passes the positive flag: %s", args)
	}
	if !strings.Contains(args, "--legacy-target-quads") {
		t.Fatalf("unchecked exact-target sends nothing, so the CLI keeps its default: %s", args)
	}

	on, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj"}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if args := strings.Join(on.Args("in.obj", "out.obj"), " "); strings.Contains(args, "--exact-target-quads") || strings.Contains(args, "--legacy-target-quads") {
		t.Fatalf("default run should omit both exact/legacy target quad flags: %s", args)
	}
}

func TestSymmetryUpsampleAndLodsGatingAndValidation(t *testing.T) {
	def := DefaultParams()
	def["inputId"] = "model.obj"
	defArgs := strings.Join(def.Args("in.obj", "out.obj"), " ")
	for _, forbidden := range []string{
		"--symmetry", "--upsample-smooth", "--upsample-levels", "--upsample-mode", "--lods",
		"--model-type", "--exact-target-quads", "--transfer-skin", "--verbose",
	} {
		if strings.Contains(defArgs, forbidden) {
			t.Fatalf("default Args() must not emit %s: %s", forbidden, defArgs)
		}
	}

	sym, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj","symmetry":"x","symmetryPlane":0,"upsampleSmooth":true,"upsampleLevels":3,"upsampleMode":"phong","bakeOrm":true,"bakeHeight":true,"bakeId":true,"lods":"100%,50%,25%"}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if err := sym.Validate(); err != nil {
		t.Fatalf("validate: %v", err)
	}
	symArgs := strings.Join(sym.Args("in.obj", "out.obj"), " ")
	for _, want := range []string{
		"--preset organic", "--log-level debug",
		"--symmetry x", "--symmetry-mode mirror", "--symmetry-tolerance 0.002",
		"--upsample-smooth", "--upsample-levels 3", "--upsample-mode phong",
		"--bake-orm", "--bake-height", "--bake-id",
		"--lods 100%,50%,25%",
	} {
		if !strings.Contains(symArgs, want) {
			t.Fatalf("Args() missing %q: %s", want, symArgs)
		}
	}
	if strings.Contains(symArgs, "--symmetry-plane") {
		t.Fatalf("symmetryPlane=0 must omit --symmetry-plane: %s", symArgs)
	}

	for _, bad := range []string{"0%", "150%", "abc", "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17"} {
		p := DefaultParams()
		p["inputId"] = "model.obj"
		p["lods"] = bad
		if err := p.Validate(); err == nil {
			t.Fatalf("expected lods=%q to fail validation", bad)
		}
	}
}

// #107: the heatmap knobs have to reach argv, and the palette has to stay off
// until a layer is asked for. Both directions matter - a switch the page shows
// but Args() never sends is a viewport that silently draws the material view.
func TestDiagnosticKnobsReachArgs(t *testing.T) {
	def := DefaultParams()
	def["inputId"] = "model.obj"
	if args := strings.Join(def.Args("in.obj", "out.obj"), " "); strings.Contains(args, "--export-diagnostic") {
		t.Fatalf("default run must not ask for a heatmap: %s", args)
	}
	if args := strings.Join(def.Args("in.obj", "out.obj"), " "); strings.Contains(args, "--diagnostic-palette") {
		t.Fatalf("default run must not send a palette: %s", args)
	}

	all, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj","exportDiagnostic":"all","diagnosticPalette":"turbo"}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if err := all.Validate(); err != nil {
		t.Fatalf("validate: %v", err)
	}
	args := strings.Join(all.Args("in.obj", "out.obj"), " ")
	for _, want := range []string{"--export-diagnostic all", "--diagnostic-palette turbo"} {
		if !strings.Contains(args, want) {
			t.Fatalf("Args() missing %q: %s", want, args)
		}
	}

	// The palette is meaningful only next to a layer: with exportDiagnostic left at
	// "none" the CLI would accept the flag and colour nothing, so it is not sent.
	paletteOnly, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj","diagnosticPalette":"turbo"}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if args := strings.Join(paletteOnly.Args("in.obj", "out.obj"), " "); strings.Contains(args, "--diagnostic-palette") {
		t.Fatalf("palette without a layer should not be sent: %s", args)
	}

	for _, bad := range []string{"deviation2", "uv", ""} {
		p := DefaultParams()
		p["inputId"] = "model.obj"
		p["exportDiagnostic"] = bad
		if bad == "" {
			continue // empty means "leave the default", which DecodeParams already handles
		}
		if err := p.Validate(); err == nil {
			t.Fatalf("exportDiagnostic=%q should fail validation", bad)
		}
	}
}

// TestArgsAcceptedByRealCli verifies that Args() produces command-line flags
// accepted by the built CLI binary under --check-only for both default and
// non-default knob combinations.
func TestArgsAcceptedByRealCli(t *testing.T) {
	bin := os.Getenv("AR_TEST_CLI_BIN")
	if bin == "" {
		for _, candidate := range []string{
			filepath.Join("..", "..", "..", "build", "cli", "dist", "autoremesher"),
			filepath.Join("..", "..", "..", "build", "cli", "dist", "autoremesher.exe"),
		} {
			if info, err := os.Stat(candidate); err == nil && !info.IsDir() {
				bin = candidate
				break
			}
		}
	}
	if bin == "" {
		t.Skip("real CLI binary not built")
	}

	tmp := t.TempDir()
	cubePath := filepath.Join(tmp, "cube.obj")
	cubeObj := strings.Join([]string{
		"v 0 0 0", "v 1 0 0", "v 1 1 0", "v 0 1 0",
		"v 0 0 1", "v 1 0 1", "v 1 1 1", "v 0 1 1",
		"f 1 2 3", "f 1 3 4", "f 5 6 7", "f 5 7 8",
		"f 1 2 6", "f 1 6 5", "f 2 3 7", "f 2 7 6",
		"f 3 4 8", "f 3 8 7", "f 4 1 5", "f 4 5 8",
	}, "\n") + "\n"
	if err := os.WriteFile(cubePath, []byte(cubeObj), 0644); err != nil {
		t.Fatalf("write cube.obj: %v", err)
	}

	toggled := DefaultParams()
	toggled["modelType"] = ModelHardSurface
	toggled["exactTargetQuads"] = "false"
	toggled["transferSkin"] = "false"
	toggled["weldPatches"] = "true"
	toggled["legacyHoles"] = "true"
	toggled["projectedCaps"] = "true"
	toggled["localRemesh"] = "true"
	toggled["uvPackByMaterial"] = "true"
	toggled["uvPaddingPx"] = "4"
	toggled["uvRelax"] = "2"
	toggled["bakeRes"] = "1024"
	toggled["bakeTextures"] = "true"
	toggled["bakeNormal"] = "true"
	toggled["minRemeshFaces"] = "100"
	toggled["threads"] = "2"
	toggled["symmetry"] = "x"
	toggled["symmetryMode"] = "soft-snap"
	toggled["symmetryPlane"] = "0.5"
	toggled["symmetryTolerance"] = "0.01"
	toggled["upsampleSmooth"] = "true"
	toggled["upsampleLevels"] = "2"
	toggled["upsampleMode"] = "phong"
	toggled["bakeOrm"] = "true"
	toggled["bakeHeight"] = "true"
	toggled["bakeId"] = "true"
	toggled["lods"] = "100%,50%"
	toggled["exportDiagnostic"] = "all"
	toggled["diagnosticPalette"] = "turbo"

	cases := []struct {
		name   string
		params Params
	}{
		{"default", DefaultParams()},
		{"toggled", toggled},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			outPath := filepath.Join(tmp, tc.name+"_out.obj")
			args := append(tc.params.Args(cubePath, outPath), "--check-only")
			cmd := exec.Command(bin, args...)
			cmd.Env = stripAutoRemesherEnv(os.Environ())
			out, err := cmd.Output()
			if err != nil {
				t.Fatalf("cli %v failed: %v", args, err)
			}
			var sawInput bool
			for _, line := range strings.Split(string(out), "\n") {
				line = strings.TrimSpace(line)
				if line == "" {
					continue
				}
				var ev struct {
					Type string `json:"type"`
					Code string `json:"code"`
				}
				if err := json.Unmarshal([]byte(line), &ev); err != nil {
					t.Fatalf("non-JSON stdout line %q: %v", line, err)
				}
				if ev.Type == "warning" && ev.Code == "deprecated_flag" {
					t.Fatalf("GUI emitted deprecated flag warning: %s", line)
				}
				if ev.Type == "input" {
					sawInput = true
				}
			}
			if !sawInput {
				t.Fatalf("expected an input event in --check-only output:\n%s", string(out))
			}
		})
	}
}
