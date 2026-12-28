package theia

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"log/syslog"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	runtimepb "github.com/perotheia/theia/go/msgs/platform_runtime"
)

// LevelTrace is Theia's level below debug.
const LevelTrace = slog.Level(-8)

func parseLevel(s string) slog.Level {
	switch strings.ToLower(s) {
	case "trace":
		return LevelTrace
	case "debug":
		return slog.LevelDebug
	case "warn", "warning":
		return slog.LevelWarn
	case "error", "err":
		return slog.LevelError
	}
	return slog.LevelInfo
}

func pushedLevel(l runtimepb.LogLevelValue) slog.Level {
	return LevelTrace + slog.Level(4*int(l)) // both scales are trace, debug, info, warn, error
}

func levelName(l slog.Level) string { return strings.ToLower(strings.TrimSpace(levelTag(l))) }

func levelTag(l slog.Level) string {
	switch {
	case l < slog.LevelDebug:
		return "TRACE"
	case l < slog.LevelInfo:
		return "DEBUG"
	case l < slog.LevelWarn:
		return "INFO "
	case l < slog.LevelError:
		return "WARN "
	}
	return "ERROR"
}

// sink takes one finished line.
type sink func(l slog.Level, line []byte)

// logHandler writes Theia's line: [INFO ] [#node] message key=value.
type logHandler struct {
	tag   string
	level *slog.LevelVar
	out   sink
	attrs string // rendered
	group string
}

func (h *logHandler) Enabled(_ context.Context, l slog.Level) bool { return l >= h.level.Level() }

func (h *logHandler) Handle(_ context.Context, r slog.Record) error {
	var b bytes.Buffer
	fmt.Fprintf(&b, "[#%s] %s%s", h.tag, r.Message, h.attrs)
	r.Attrs(func(a slog.Attr) bool { writeAttr(&b, h.group, a); return true })
	h.out(r.Level, b.Bytes())
	return nil
}

func (h *logHandler) WithAttrs(as []slog.Attr) slog.Handler {
	c := *h
	var b bytes.Buffer
	for _, a := range as {
		writeAttr(&b, h.group, a)
	}
	c.attrs += b.String()
	return &c
}

func (h *logHandler) WithGroup(g string) slog.Handler {
	c := *h
	if g != "" {
		c.group += g + "."
	}
	return &c
}

func writeAttr(b *bytes.Buffer, group string, a slog.Attr) {
	v := a.Value.Resolve()
	if a.Equal(slog.Attr{}) {
		return
	}
	if v.Kind() == slog.KindGroup {
		if a.Key != "" {
			group += a.Key + "."
		}
		for _, x := range v.Group() {
			writeAttr(b, group, x)
		}
		return
	}
	s := v.String()
	if s == "" || strings.ContainsAny(s, " \t\n\"=") {
		s = strconv.Quote(s)
	}
	fmt.Fprintf(b, " %s%s=%s", group, a.Key, s)
}

func newLogger(tag string) (*slog.Logger, *slog.LevelVar) {
	lvl := new(slog.LevelVar)
	lvl.Set(parseLevel(os.Getenv("THEIA_LOG_LEVEL")))
	return slog.New(&logHandler{tag: tag, level: lvl, out: openSink(os.Getenv("THEIA_LOGGER"), tag)}), lvl
}

var writeMu sync.Mutex

func fileLine(l slog.Level, line []byte, stamp bool) []byte {
	var b bytes.Buffer
	if stamp {
		b.WriteString(time.Now().UTC().Format("2006-01-02T15:04:05.000Z "))
	}
	fmt.Fprintf(&b, "[%s] %s\n", levelTag(l), line)
	return b.Bytes()
}

func lineSink(w io.Writer, stamp bool) sink {
	return func(l slog.Level, line []byte) {
		b := fileLine(l, line, stamp)
		writeMu.Lock()
		defer writeMu.Unlock()
		w.Write(b)
	}
}

// openSink understands THEIA_LOGGER: stdio (default), null, file:PATH[;max=SIZE[;keep=N]], syslog.
func openSink(spec, tag string) sink {
	kind, arg, _ := strings.Cut(spec, ":")
	stderr := lineSink(os.Stderr, false)
	var err error
	switch strings.ToLower(kind) {
	case "", "stdio":
		return stderr
	case "null":
		return func(slog.Level, []byte) {}
	case "file":
		var t logFile
		if t, err = parseLogFile(arg); err != nil {
			break
		}
		path := isolatedPath(t.path)
		if t.max > 0 {
			t.path = path
			var f *limitedFile
			if f, err = limitedFileOf(t); err == nil {
				return lineSink(f, true)
			}
			break
		}
		if err = os.MkdirAll(filepath.Dir(path), 0o755); err == nil {
			var f *os.File
			if f, err = os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644); err == nil {
				return lineSink(f, true)
			}
		}
	case "syslog":
		var w *syslog.Writer
		if w, err = syslog.New(syslog.LOG_USER|syslog.LOG_INFO, tag); err == nil {
			return func(l slog.Level, line []byte) {
				s := string(line)
				switch {
				case l >= slog.LevelError:
					w.Err(s)
				case l >= slog.LevelWarn:
					w.Warning(s)
				case l >= slog.LevelInfo:
					w.Info(s)
				default:
					w.Debug(s)
				}
			}
		}
	default:
		err = fmt.Errorf("unknown kind")
	}
	fmt.Fprintf(os.Stderr, "[theia] logger: THEIA_LOGGER=%q: %v, using stdio\n", spec, err)
	return stderr
}

// logFile is what follows "file:" in THEIA_LOGGER: PATH[;max=SIZE[;keep=N]]. The words, the limits and what happens at
// them are LogFile.hh's (LogFileTarget); platform/runtime/test/log_targets.txt holds both to it.
type logFile struct {
	path string
	max  int64 // bytes, 0: no limit
	keep int
}

func parseLogFile(arg string) (logFile, error) {
	words := strings.Split(arg, ";")
	t := logFile{path: words[0]}
	number := func(s string) (int64, bool) { // digits alone, at most nine of them
		if s == "" || len(s) > 9 || strings.Trim(s, "0123456789") != "" {
			return 0, false
		}
		n, err := strconv.ParseInt(s, 10, 64)
		return n, err == nil
	}
	for _, word := range words[1:] {
		name, value, _ := strings.Cut(word, "=")
		switch {
		case name == "max" && t.max == 0:
			digits, shift := value, 0
			for unit, by := range map[string]int{"K": 10, "M": 20, "G": 30} {
				if d, ok := strings.CutSuffix(value, unit); ok {
					digits, shift = d, by
				}
			}
			n, ok := number(digits)
			if t.max = n << shift; !ok || t.max < 1024 {
				return logFile{}, fmt.Errorf("max is a size of 1K or more, not '%s'", value)
			}
		case name == "keep" && t.keep == 0:
			n, ok := number(value)
			if !ok || n < 1 || n > 99 {
				return logFile{}, fmt.Errorf("keep is 1 to 99, not '%s'", value)
			}
			t.keep = int(n)
		default:
			return logFile{}, fmt.Errorf("'%s' is not max=SIZE or keep=N, each once", word)
		}
	}
	switch {
	case t.path == "" && t.max > 0:
		return logFile{}, errors.New("no path")
	case t.keep > 0 && t.max == 0:
		return logFile{}, errors.New("keep without max")
	case t.max > 0 && t.keep == 0:
		t.keep = 4
	}
	return t, nil
}

// limitedFile is a log file with a limit, one for each path in a process. Its Write is called under writeMu (lineSink).
type limitedFile struct {
	logFile
	f    *os.File
	size int64
}

var limitedFiles = map[string]*limitedFile{} // under writeMu

func limitedFileOf(t logFile) (*limitedFile, error) {
	writeMu.Lock()
	defer writeMu.Unlock()
	if l := limitedFiles[t.path]; l != nil {
		return l, nil
	}
	if err := os.MkdirAll(filepath.Dir(t.path), 0o755); err != nil {
		return nil, err
	}
	// Opened and locked, it may meanwhile be somebody's PATH.1: then the new PATH is asked for.
	for tries := 0; tries < 10; tries++ {
		f, err := openLog(t.path, 0)
		if err != nil {
			return nil, err
		}
		here, err1 := f.Stat()
		there, err2 := os.Stat(t.path)
		if err1 == nil && err2 == nil && os.SameFile(here, there) {
			l := &limitedFile{t, f, here.Size()}
			limitedFiles[t.path] = l
			return l, nil
		}
		f.Close()
	}
	return nil, fmt.Errorf("'%s' changes all the time", t.path)
}

// openLog opens a file for one writer: the lock is the open file's and ends with it. A file system without locks refuses nobody.
func openLog(path string, more int) (*os.File, error) {
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND|more, 0o644)
	if err != nil {
		return nil, err
	}
	if syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) == syscall.EWOULDBLOCK {
		f.Close()
		return nil, fmt.Errorf("another process writes '%s'", path)
	}
	return f, nil
}

func (l *limitedFile) Write(line []byte) (int, error) {
	if l.size > 0 && l.size+int64(len(line)) > l.max {
		l.next()
	}
	n, err := l.f.Write(line)
	l.size += int64(n)
	return n, err
}

// next begins a new file, everything that can fail first: at every moment there is a file to write to, and a PATH: it
// gets its second name PATH.1 and is then replaced. Who follows PATH sees its inode change only when the last line is in
// the old one. Where the file system has no second names it is renamed. A file that cannot be renamed is emptied.
func (l *limitedFile) next() {
	old := func(i int) string { return l.path + "." + strconv.Itoa(i) }
	fresh := l.path + ".new"
	if f, err := openLog(fresh, os.O_TRUNC); err == nil {
		for i := l.keep; i > 1; i-- {
			os.Rename(old(i-1), old(i))
		}
		os.Remove(old(1)) // with keep=1 it is the one that goes
		linked := os.Link(l.path, old(1)) == nil
		var err error
		if !linked {
			err = os.Rename(l.path, old(1))
		}
		if err == nil || errors.Is(err, os.ErrNotExist) {
			if os.Rename(fresh, l.path) == nil {
				l.f.Close()
				l.f, l.size = f, 0
				return
			}
			if linked {
				os.Remove(old(1))
			} else {
				os.Rename(old(1), l.path)
			}
		}
		f.Close()
		os.Remove(fresh)
	}
	if l.f.Truncate(0) == nil {
		l.size = 0
	}
	n, _ := l.f.Write(fileLine(slog.LevelWarn, []byte("[theia] logger: this file could not be renamed at its limit, so it was emptied"), true))
	l.size += int64(n)
}

// isolatedPath keeps the log files of a second supervisor on one host apart
// (Logger.cc isolated_log_path).
func isolatedPath(path string) string {
	n := stackInstance()
	if n == 0 {
		return path
	}
	return filepath.Join(filepath.Dir(path), fmt.Sprintf("i%d", n), filepath.Base(path))
}
