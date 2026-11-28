package job

import (
	"encoding/json"
	"fmt"
	"os"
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
			if row["type"] != "int" && row["type"] != "range" && row["type"] != "log" {
				t.Errorf("%s: page renders %q, table says numeric", k.name, row["type"])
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
	if args := strings.Join(on.Args("in.obj", "out.obj"), " "); !strings.Contains(args, "--exact-target-quads") {
		t.Fatalf("default run lost the exact flag: %s", args)
	}
}
