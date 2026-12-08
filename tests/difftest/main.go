// Command difftest regenerates the differential-gate golden for the C++
// port (docs/CPP-PORT-PLAN.md phase 3, slice 3.5). It drives the REAL Go
// store and index in-process over the scripted mutation corpus at
// cpp/testing/difftest/script.json and records every query-family step's
// projection as id-masked JSON; the C++ differential test replays the
// same script against the real C++ store+index and compares.
//
// Note ids are random ULIDs, so projections MASK them: the script names
// notes symbolically ($n1, $n2, ...) and the golden records ref names.
// CORPUS INVARIANT (enforced here): every mutation advances the clock,
// so every note carries a DISTINCT modified stamp at every snapshot —
// ORDER BY modified DESC, id DESC stays deterministic without the id
// tie-break ever engaging. A tie fails generation LOUD.
//
// CompleteStep is deliberately absent from the corpus: its apply closure
// is not scriptable, and chain advance is orthogonal to index queries
// (claim/fail_step cover the processing-status space).
//
// Usage (from the repository root):
//
//	go build -o <scratch>/difftest-gen ./tests/difftest
//	<scratch>/difftest-gen -script cpp/testing/difftest/script.json \
//	    -out cpp/testing/difftest/golden.json
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"time"

	"lucien/internal/index"
	"lucien/internal/notestore"
)

type script struct {
	BaseEpochSec int64  `json:"base_epoch_sec"`
	Steps        []step `json:"steps"`
}

type step struct {
	Op       string `json:"op"`
	Seconds  int    `json:"seconds"`
	Ref      string `json:"ref"`
	Text     string `json:"text"`
	Tags     [][]string `json:"tags"`
	State    string `json:"state"`
	Priority *int   `json:"priority"`

	// create's optional timer offsets (seconds from the frozen clock).
	RemindOffsetSec *int `json:"remind_offset_sec"`
	DeferOffsetSec  *int `json:"defer_offset_sec"`

	// edit's concurrency anchor: base_modified = clock - lag.
	BaseModifiedLagSec *int `json:"base_modified_lag_sec"`

	// fail_step.
	RetryCount     int  `json:"retry_count"`
	RetryOffsetSec *int `json:"retry_offset_sec"`
	LastError      string `json:"last_err"`
	StepName       string `json:"step"`

	// query / discover_due.
	Filters filtersSpec `json:"filters"`
	Limit   int         `json:"limit"`
}

type filtersSpec struct {
	States             []string `json:"states"`
	Tags               []string `json:"tags"`
	Q                  string   `json:"q"`
	MinAgeSec          *int     `json:"min_age_sec"`
	MaxAgeSec          *int     `json:"max_age_sec"`
	ModifiedSinceLagSec *int    `json:"modified_since_lag_sec"`
	RemindDue          bool     `json:"remind_due"`
	DeferDue           bool     `json:"defer_due"`
	ProcessingStatus   string   `json:"processing_status"`
	Limit              *int     `json:"limit"`
	Offset             *int     `json:"offset"`
}

func main() {
	scriptPath := flag.String("script", "cpp/testing/difftest/script.json", "mutation corpus")
	outPath := flag.String("out", "cpp/testing/difftest/golden.json", "golden output")
	flag.Parse()

	// The store logs every mutation at INFO; the golden is the deliverable.
	slog.SetDefault(slog.New(slog.NewTextHandler(io.Discard, nil)))

	raw, err := os.ReadFile(*scriptPath)
	die(err)
	var sc script
	die(json.Unmarshal(raw, &sc))
	if len(sc.Steps) == 0 {
		die(fmt.Errorf("empty corpus"))
	}

	work, err := os.MkdirTemp("", "lucien-difftest-*")
	die(err)
	defer os.RemoveAll(work)

	x, err := index.Open(filepath.Join(work, "index.sqlite"))
	die(err)
	defer x.Close()

	base := time.Unix(sc.BaseEpochSec, 0).UTC()
	clock := base
	vcs := &notestore.NullVCS{}
	s := notestore.New(work, vcs, x, nil)
	s.SetClock(func() time.Time { return clock })
	die(s.Init())

	refs := map[string]string{} // ref -> id
	refOf := func(id string) string {
		for ref, got := range refs {
			if got == id {
				return ref
			}
		}
		die(fmt.Errorf("note id %s is not a scripted ref (corpus bug)", id))
		return ""
	}
	requireRef := func(ref string) string {
		id, ok := refs[ref]
		if !ok {
			die(fmt.Errorf("undefined ref %s (corpus bug)", ref))
		}
		return id
	}

	type snapshot struct {
		Step   int    `json:"step"`
		Op     string `json:"op"`
		Result any    `json:"result"`
	}
	var snaps []snapshot

	for i, st := range sc.Steps {
		at := func(err error) {
			if err != nil {
				die(fmt.Errorf("step %d (%s): %w", i, st.Op, err))
			}
		}
		switch st.Op {
		case "advance_clock":
			clock = clock.Add(time.Duration(st.Seconds) * time.Second)

		case "create":
			req := notestore.CreateRequest{SourceKind: "text", Text: st.Text}
			for _, t := range st.Tags {
				if len(t) != 2 {
					die(fmt.Errorf("step %d: tag must be [name, by]", i))
				}
				req.Tags = append(req.Tags, notestore.Tag{Name: t[0], By: t[1]})
			}
			req.State = st.State
			if st.Priority != nil {
				req.Priority = *st.Priority
			}
			if st.RemindOffsetSec != nil {
				t := clock.Add(time.Duration(*st.RemindOffsetSec) * time.Second)
				req.RemindAt = &t
			}
			if st.DeferOffsetSec != nil {
				t := clock.Add(time.Duration(*st.DeferOffsetSec) * time.Second)
				req.DeferUntil = &t
			}
			n, err := s.Create(req)
			at(err)
			refs[st.Ref] = n.ID

		case "append_text":
			_, err := s.AppendText(requireRef(st.Ref), st.Text)
			at(err)

		case "edit":
			if st.BaseModifiedLagSec == nil {
				die(fmt.Errorf("step %d: edit needs base_modified_lag_sec", i))
			}
			p := notestore.Patch{}
			if st.State != "" {
				state := st.State
				p.State = &state
			}
			if st.Priority != nil {
				pr := *st.Priority
				p.Priority = &pr
			}
			if len(st.Tags) > 0 {
				tags := []notestore.Tag{}
				for _, t := range st.Tags {
					if len(t) != 2 {
						die(fmt.Errorf("step %d: tag must be [name, by]", i))
					}
					tags = append(tags, notestore.Tag{Name: t[0], By: t[1]})
				}
				p.Tags = &tags
			}
			baseMod := clock.Add(-time.Duration(*st.BaseModifiedLagSec) * time.Second)
			_, err := s.Edit(requireRef(st.Ref), p, baseMod)
			at(err)

		case "delete":
			at(s.Delete(requireRef(st.Ref)))

		case "claim":
			_, err := s.Claim(requireRef(st.Ref))
			at(err)

		case "fail_step":
			var nextRetry *time.Time
			if st.RetryOffsetSec != nil {
				t := clock.Add(time.Duration(*st.RetryOffsetSec) * time.Second)
				nextRetry = &t
			}
			_, err := s.FailStep(requireRef(st.Ref), st.StepName, st.RetryCount, nextRetry, st.LastError)
			at(err)

		case "query":
			f := index.Filters{Now: clock}
			f.States = st.Filters.States
			f.Tags = st.Filters.Tags
			f.Q = st.Filters.Q
			if st.Filters.MinAgeSec != nil {
				f.MinAge = time.Duration(*st.Filters.MinAgeSec) * time.Second
			}
			if st.Filters.MaxAgeSec != nil {
				f.MaxAge = time.Duration(*st.Filters.MaxAgeSec) * time.Second
			}
			if st.Filters.ModifiedSinceLagSec != nil {
				t := clock.Add(-time.Duration(*st.Filters.ModifiedSinceLagSec) * time.Second)
				f.ModifiedSince = &t
			}
			f.RemindDue = st.Filters.RemindDue
			f.DeferDue = st.Filters.DeferDue
			f.ProcessingStatus = st.Filters.ProcessingStatus
			if st.Filters.Limit != nil {
				f.Limit = *st.Filters.Limit
			}
			if st.Filters.Offset != nil {
				f.Offset = *st.Filters.Offset
			}
			res, err := x.Query(f)
			at(err)
			seen := map[string]bool{}
			notes := []any{}
			for _, sm := range res.Notes {
				mod := sm.Modified.UTC().Format(time.RFC3339)
				if seen[mod] {
					die(fmt.Errorf("step %d: modified tie %s — corpus broke the "+
						"id-independence invariant (ORDER BY id DESC would engage)", i, mod))
				}
				seen[mod] = true
				tagPairs := []any{}
				for _, t := range sm.Tags {
					tagPairs = append(tagPairs, []any{t.Name, t.By})
				}
				notes = append(notes, map[string]any{
					"id":          refOf(sm.ID),
					"state":       sm.State,
					"priority":    sm.Priority,
					"created":     sm.Created.UTC().Format(time.RFC3339),
					"modified":    mod,
					"source_kind": sm.Source.Kind,
					"step":        sm.Proc.Step,
					"status":      sm.Proc.Status,
					"snippet":     sm.Snippet,
					"tags":        tagPairs,
				})
			}
			snaps = append(snaps, snapshot{i, "query", map[string]any{
				"total": res.Total, "notes": notes,
			}})

		case "discover_due":
			ids, err := x.DiscoverDue(clock, st.Limit)
			at(err)
			masked := []any{}
			for _, id := range ids {
				masked = append(masked, refOf(id))
			}
			snaps = append(snaps, snapshot{i, "discover_due", map[string]any{
				"ids": masked,
			}})

		case "earliest_retry":
			t, err := x.EarliestRetry(clock)
			at(err)
			var offset any
			if t != nil {
				offset = int(t.UTC().Sub(base).Seconds())
			}
			snaps = append(snaps, snapshot{i, "earliest_retry", map[string]any{
				"offset_sec": offset,
			}})

		case "tags":
			tcs, err := x.Tags()
			at(err)
			list := []any{}
			for _, tc := range tcs {
				list = append(list, map[string]any{"tag": tc.Tag, "count": tc.Count})
			}
			snaps = append(snaps, snapshot{i, "tags", map[string]any{
				"tags": list,
			}})

		default:
			die(fmt.Errorf("step %d: unknown op %q", i, st.Op))
		}
	}

	golden := map[string]any{
		"base_epoch_sec": sc.BaseEpochSec,
		"snapshots":      snaps,
	}
	out, err := json.MarshalIndent(golden, "", "  ")
	die(err)
	out = append(out, '\n')
	die(os.WriteFile(*outPath, out, 0o644))
	fmt.Printf("wrote %d snapshots to %s\n", len(snaps), *outPath)
}

func die(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, "difftest:", err)
		os.Exit(1)
	}
}