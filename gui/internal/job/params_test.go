package job

import (
	"encoding/json"
	"reflect"
	"strings"
	"testing"
)

// paramsWire exists because Params has to tell "absent" from "zero": a bool
// cannot distinguish an omitted field from false.  The cost of that shape is
// that a field can be added to Params and forgotten in the wire struct, and
// nothing complains -- the control stays in the web UI (index.html drives every
// row off data-param), posts its value, and the value is dropped.  That is
// exactly what happened to Deviation: the checkbox at index.html:104 sent
// "deviation":false and the job still ran with --deviation.
func TestParamsWireCoversEveryField(t *testing.T) {
	params := jsonTagNames(reflect.TypeOf(Params{}))
	wire := jsonTagNames(reflect.TypeOf(paramsWire{}))
	if len(params) == 0 || len(wire) == 0 {
		t.Fatalf("no json tags found: params=%d wire=%d", len(params), len(wire))
	}
	for name := range params {
		if !wire[name] {
			t.Errorf("Params field %q has no paramsWire counterpart: the request body cannot set it", name)
		}
	}
	for name := range wire {
		if !params[name] {
			t.Errorf("paramsWire decodes %q but Params has no such field: the value is read and thrown away", name)
		}
	}
}

func jsonTagNames(t reflect.Type) map[string]bool {
	names := make(map[string]bool, t.NumField())
	for i := 0; i < t.NumField(); i++ {
		tag := t.Field(i).Tag.Get("json")
		if tag == "" || tag == "-" {
			continue
		}
		if comma := strings.IndexByte(tag, ','); comma >= 0 {
			tag = tag[:comma]
		}
		names[tag] = true
	}
	return names
}

// The regression the wire-coverage test generalises: an unchecked "Measure
// deviation" box has to reach argv, both ways.
func TestDecodeParamsHonoursDeviation(t *testing.T) {
	off, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj","deviation":false}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if off.Deviation {
		t.Fatal("deviation:false was ignored: Deviation is still true")
	}
	if args := strings.Join(off.Args("in.obj", "out.obj"), " "); strings.Contains(args, "--deviation") {
		t.Fatalf("deviation:false still emits --deviation: %s", args)
	}

	on, err := DecodeParams(strings.NewReader(`{"inputId":"model.obj"}`))
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if !on.Deviation {
		t.Fatal("omitting deviation must keep the documented default (true)")
	}
	if args := strings.Join(on.Args("in.obj", "out.obj"), " "); !strings.Contains(args, "--deviation") {
		t.Fatalf("default run lost --deviation: %s", args)
	}
}

// Params is also the shape the report path decodes; keep the round trip honest.
func TestParamsJSONRoundTripIncludesDeviation(t *testing.T) {
	p := DefaultParams()
	p.Deviation = false
	body, err := json.Marshal(p)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	if !strings.Contains(string(body), "\"deviation\":false") {
		t.Fatalf("marshalled Params lost deviation: %s", body)
	}
}
