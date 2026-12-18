package main

import "testing"

func TestChain(t *testing.T) {
	keys := []string{"a", "b", "c"}
	for _, c := range []struct {
		name         string
		done, failed []bool
		always       bool
		want         []stepState
	}{
		{"untouched cable section stays quiet", []bool{false, false, false}, []bool{false, false, false}, false,
			[]stepState{stTodo, stTodo, stTodo}},
		{"ODIS section always shows its next step", []bool{false, false, false}, []bool{false, false, false}, true,
			[]stepState{stNext, stTodo, stTodo}},
		{"started: first open step is next", []bool{true, false, false}, []bool{false, false, false}, false,
			[]stepState{stDone, stNext, stTodo}},
		{"failed step is red and nothing after it is next", []bool{true, false, false}, []bool{false, true, false}, false,
			[]stepState{stDone, stFailed, stTodo}},
		{"done out of order", []bool{false, true, true}, []bool{false, false, false}, false,
			[]stepState{stNext, stDone, stDone}},
		{"all done", []bool{true, true, true}, []bool{false, false, false}, false,
			[]stepState{stDone, stDone, stDone}},
	} {
		st := map[string]stepInfo{}
		chain(st, keys, c.done, c.failed, c.always)
		for i, k := range keys {
			if st[k].state != c.want[i] {
				t.Errorf("%s: step %s = %d, want %d", c.name, k, st[k].state, c.want[i])
			}
		}
	}
}
