package theia

import (
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"log/slog"
)

// The table is the C++ logger's too (platform/runtime/test/test_log_limit.cc).
func TestLogFileWords(t *testing.T) {
	text, err := os.ReadFile("../platform/runtime/test/log_targets.txt")
	if err != nil {
		t.Fatal(err)
	}
	cases := 0
	for _, line := range strings.Split(strings.TrimSuffix(string(text), "\n"), "\n") {
		if strings.HasPrefix(line, "#") {
			continue
		}
		words, want, _ := strings.Cut(line, " | ")
		got := "wrong"
		if f, err := parseLogFile(words); err == nil {
			got = fmt.Sprintf("%s | %d | %d", f.path, f.max, f.keep)
		}
		if got != want {
			t.Errorf("%q: %s, want %s", words, got, want)
		}
		cases++
	}
	if cases < 30 {
		t.Errorf("%d cases: the table was not read", cases)
	}
}

func read(t *testing.T, path string) string {
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

// Without a limit nothing is other than ever: the line, the mode, appended, no other file, however long it gets.
func TestLogFileWithoutLimit(t *testing.T) {
	path := filepath.Join(t.TempDir(), "d", "x.log")
	for i := 0; i < 2; i++ {
		out := openSink("file:"+path, "x")
		for j := 0; j < 100; j++ {
			out(slog.LevelInfo, []byte("[#x] line"))
		}
	}
	got := read(t, path)
	if !regexp.MustCompile(`^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z \[INFO \] \[#x\] line\n){200}$`).MatchString(got) {
		t.Errorf("%q", got)
	}
	if in, _ := os.ReadDir(filepath.Dir(path)); len(in) != 1 {
		t.Errorf("%d files", len(in))
	}
}

func TestLogFileLimit(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.log")
	os.WriteFile(path, []byte(strings.Repeat("o", 1000)+"\n"), 0o644) // from before a restart: it counts
	a, b := openSink("file:"+path+";max=1K;keep=2", "a"), openSink("file:"+path+";max=1K;keep=2", "b")
	a(slog.LevelInfo, []byte("0"))
	if got := read(t, path+".1"); len(got) != 1001 {
		t.Errorf("the old file: %d bytes", len(got))
	}
	for i := 1; i < 100; i++ { // two nodes of one process, one file: every line once, in order
		(map[bool]sink{true: a, false: b})[i%2 == 0](slog.LevelInfo, []byte(fmt.Sprint(i)))
	}
	last := 0
	for _, p := range []string{path + ".2", path + ".1", path} {
		text := read(t, p)
		if len(text) > 1024 {
			t.Errorf("%s: %d bytes", p, len(text))
		}
		for _, line := range strings.Split(strings.TrimSuffix(text, "\n"), "\n") {
			var n int
			fmt.Sscan(line[strings.LastIndex(line, " ")+1:], &n)
			if last != 0 && n != last+1 {
				t.Errorf("%d after %d", n, last)
			}
			last = n
		}
	}
	if last != 99 {
		t.Errorf("the last line is %d", last)
	}
	for _, p := range []string{path + ".3", path + ".new"} {
		if _, err := os.Stat(p); err == nil {
			t.Errorf("%s is there", p)
		}
	}
	// Somebody else's: refused. The lock is the open file's, so another one of this process is as another process.
	if _, err := openLog(path, 0); err == nil || !strings.Contains(err.Error(), "another process writes") {
		t.Error("a second writer: ", err)
	}
}

func TestLogFileCannotBeRenamed(t *testing.T) {
	if os.Getuid() == 0 {
		t.Skip("root may write everywhere")
	}
	dir := t.TempDir()
	path := filepath.Join(dir, "x.log")
	out := openSink("file:"+path+";max=1K", "x")
	os.Chmod(dir, 0o555)
	defer os.Chmod(dir, 0o755)
	for i := 0; i < 200; i++ {
		out(slog.LevelInfo, []byte(fmt.Sprint("line ", i)))
	}
	got := read(t, path)
	if len(got) > 1024 || !strings.Contains(got, "it was emptied") || !strings.HasSuffix(got, " line 199\n") {
		t.Errorf("%d bytes: %q", len(got), got)
	}
}
