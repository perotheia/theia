package theia

import (
	"bytes"
	"context"
	"fmt"
	"io"
	"log/slog"
	"log/syslog"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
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

func lineSink(w io.Writer, stamp bool) sink {
	return func(l slog.Level, line []byte) {
		var b bytes.Buffer
		if stamp {
			b.WriteString(time.Now().UTC().Format("2006-01-02T15:04:05.000Z "))
		}
		fmt.Fprintf(&b, "[%s] %s\n", levelTag(l), line)
		writeMu.Lock()
		defer writeMu.Unlock()
		w.Write(b.Bytes())
	}
}

// openSink understands THEIA_LOGGER: stdio (default), null, file:PATH, syslog.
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
		path := isolatedPath(arg)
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

// isolatedPath keeps the log files of a second supervisor on one host apart
// (Logger.cc isolated_log_path).
func isolatedPath(path string) string {
	n, err := strconv.ParseUint(os.Getenv("THEIA_PG_SUPERVISOR_INSTANCE"), 10, 32)
	if err != nil || n == 0 {
		return path
	}
	return filepath.Join(filepath.Dir(path), fmt.Sprintf("i%d", n), filepath.Base(path))
}
