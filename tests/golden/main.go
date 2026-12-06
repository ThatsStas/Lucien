// Command golden regenerates the byte-parity corpus for the C++ port
// (docs/CPP-PORT-PLAN.md phase 0). It drives the REAL store and worker
// in-process: the store is the only writer of note files (DESIGN.md 2),
// so the JSON it produces is exactly what the production HTTP API writes.
// The audio fixture is read from disk and the worker posts it to a
// stub_whisper started on loopback, the same wiring the system tests use;
// no file ever leaves this host.
//
// Usage (from the repository root):
//
//	go build -o <scratch>/golden-gen ./tests/golden
//	go build -o <scratch>/stub_whisper ./tests/stubs/stub_whisper
//	<scratch>/golden-gen -stub-bin <scratch>/stub_whisper -out cpp/testing/golden
//
// Scenarios produced:
//
//	text-pristine.json      untouched text note (pins nulls and empty arrays)
//	text-patched.json       tagged text note, then a priority edit
//	html-escaped.json       text note with <, >, &, quotes and non-ASCII
//	                        (pins Go's HTML escaping and UTF-8 passthrough)
//	audio-transcribed.json  audio note walked through stub_whisper to a
//	                        transcript entry, parked at step tag
//	trashed-note.json       deleted note, copied from .trash/
package main

import (
	"bufio"
	"context"
	"flag"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"time"

	"lucien/internal/config"
	"lucien/internal/index"
	"lucien/internal/notestore"
	"lucien/internal/worker"
)

var addrRE = regexp.MustCompile(`addr=127\.0\.0\.1:(\d+)`)

func main() {
	stubBin := flag.String("stub-bin", "", "path to a built stub_whisper binary (required)")
	outDir := flag.String("out", "cpp/testing/golden", "directory to write the corpus into")
	fixture := flag.String("fixture", "tests/fixtures/sample.m4a", "audio fixture path")
	flag.Parse()
	if *stubBin == "" {
		die(fmt.Errorf("-stub-bin is required"))
	}

	work, err := os.MkdirTemp("", "lucien-golden-*")
	die(err)
	defer os.RemoveAll(work)
	notesDir := filepath.Join(work, "notes")
	die(os.MkdirAll(notesDir, 0o755))

	log := slog.New(slog.NewTextHandler(io.Discard, nil))
	idx, err := index.Open(filepath.Join(work, "index.sqlite"))
	die(err)
	defer idx.Close()

	store := notestore.New(notesDir, &notestore.Git{Dir: notesDir, Log: log}, idx, log)
	die(store.Init())

	// stub_whisper on loopback, ok mode: 200 + "stub transcript" instantly.
	stub := exec.Command(*stubBin, "-port", "0", "-mode", "ok")
	stubErr, err := stub.StderrPipe()
	die(err)
	die(stub.Start())
	defer func() {
		_ = stub.Process.Kill()
		_, _ = stub.Process.Wait()
	}()
	whisperURL := fmt.Sprintf("http://127.0.0.1:%d/v1/audio/transcriptions", waitForAddr(stubErr))

	cfg := &config.Config{
		WhisperURL:            whisperURL,
		WhisperLanguage:       "auto",
		WorkerIdlePollSeconds: 1,
		BackoffBaseSeconds:    1,
		BackoffFactor:         2,
		BackoffCapSeconds:     5,
		MaxRetries:            10,
	}
	w := worker.New(store, idx, cfg, log)
	w.ResetRunning()
	ctx := context.Background()

	// 1. Pristine text note: no tags, no edits. Pins explicit nulls on
	// optionals, [] collections and whole-second RFC 3339 timestamps.
	pristine, err := store.Create(notestore.CreateRequest{
		SourceKind: "text",
		Text:       "golden pristine text note",
	})
	die(err)

	// 2. Tagged text note, then a priority edit (commit "edit <id>").
	tagged, err := store.Create(notestore.CreateRequest{
		SourceKind: "text",
		Text:       "golden tagged text note",
		Tags:       []notestore.Tag{{Name: "golden", By: "human"}},
	})
	die(err)
	prio := 3
	_, err = store.Edit(tagged.ID, notestore.Patch{Priority: &prio}, tagged.Modified)
	die(err)

	// 3. Trashed note: deleted, so its JSON lives under .trash/.
	trashMe, err := store.Create(notestore.CreateRequest{
		SourceKind: "text",
		Text:       "golden note destined for trash",
	})
	die(err)
	die(store.Delete(trashMe.ID))

	// 4. HTML-escaping pin: Go's encoder escapes <, > and & (and U+2028/9);
	// nlohmann/json emits them raw by default. Non-ASCII pins UTF-8
	// passthrough. Real notes routinely contain these characters.
	htmlNote, err := store.Create(notestore.CreateRequest{
		SourceKind: "text",
		Text:       "golden html note: a<b & c>d \"quoted\" éè",
	})
	die(err)

	// 5. Audio note walked through the worker to a transcript entry. The
	// chain parks at step tag because phase 1 registers transcribe only.
	audioData, err := os.Open(*fixture)
	die(err)
	audio, err := store.Create(notestore.CreateRequest{
		SourceKind: "audio",
		Audio:      audioData,
		AudioExt:   "m4a",
	})
	audioData.Close()
	die(err)

	deadline := time.Now().Add(30 * time.Second)
	for {
		n, rerr := store.Read(audio.ID)
		die(rerr)
		if n.Processing.Step != notestore.StepTranscribe {
			break
		}
		if time.Now().After(deadline) {
			die(fmt.Errorf("audio note did not leave transcribe in 30s: %+v", n.Processing))
		}
		w.Pass(ctx)
		time.Sleep(50 * time.Millisecond)
	}

	die(os.MkdirAll(*outDir, 0o755))
	copyFile(filepath.Join(notesDir, pristine.ID+".json"), filepath.Join(*outDir, "text-pristine.json"))
	copyFile(filepath.Join(notesDir, tagged.ID+".json"), filepath.Join(*outDir, "text-patched.json"))
	copyFile(filepath.Join(notesDir, htmlNote.ID+".json"), filepath.Join(*outDir, "html-escaped.json"))
	copyFile(filepath.Join(notesDir, audio.ID+".json"), filepath.Join(*outDir, "audio-transcribed.json"))
	copyFile(filepath.Join(notesDir, ".trash", trashMe.ID+".json"), filepath.Join(*outDir, "trashed-note.json"))

	fmt.Printf("golden: corpus in %s (pristine=%s patched=%s html=%s audio=%s trashed=%s)\n",
		*outDir, pristine.ID, tagged.ID, htmlNote.ID, audio.ID, trashMe.ID)
}

// waitForAddr reads the stub's stderr until it announces its bound port,
// then keeps draining the pipe so the stub never blocks on a full buffer.
func waitForAddr(r io.Reader) int {
	addrCh := make(chan int, 1)
	go func() {
		sc := bufio.NewScanner(r)
		for sc.Scan() {
			if m := addrRE.FindStringSubmatch(sc.Text()); m != nil {
				p, convErr := strconv.Atoi(m[1])
				if convErr == nil {
					select {
					case addrCh <- p:
					default:
					}
				}
			}
		}
	}()
	select {
	case p := <-addrCh:
		return p
	case <-time.After(15 * time.Second):
		die(fmt.Errorf("stub never announced addr=127.0.0.1:<port>"))
	}
	return 0
}

func copyFile(src, dst string) {
	in, err := os.Open(src)
	die(err)
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
	die(err)
	defer out.Close()
	_, err = io.Copy(out, in)
	die(err)
}

func die(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, "golden:", err)
		os.Exit(1)
	}
}
