// A log file's words and its limit: for Logger.cc, and for the log service, which follows such files. It is not among
// the runtime's headers (include/) on purpose: a view library is refused by a process whose headers differ from those it
// was built with (library/RuntimeId.hh), and nothing here concerns a library.
#pragma once

#include <memory>
#include <string>

#include "Logger.hh"

namespace theia::runtime {

// What follows "file:" in a spec: PATH[;max=SIZE[;keep=N]]. SIZE is bytes, or with K, M or G (1024s); at least 1K.
// A file that would grow past `max` becomes PATH.1, the older ones PATH.2 .. PATH.keep, and a new PATH begins: at most
// (keep + 1) * max on the disk. keep: 1 to 99, 4 when it is not said. Without `max` the file grows without end, as ever.
// go/log.go reads the same words; platform/runtime/test/log_targets.txt holds both to it.
struct LogFileTarget {
  std::string path;
  unsigned long long max_bytes{0};  // 0: no limit
  unsigned keep{0};
  std::string error;                // not empty: the words are wrong, nothing else here counts
};
LogFileTarget parse_log_file(const std::string& arg);

// A file with a limit has one writer: the loggers of one process share it, another process is refused it (stderr says so,
// and its lines go there). A file that cannot be renamed is emptied at its limit: the limit holds.
std::shared_ptr<Logger> MakeFileLogger(const LogFileTarget& target) noexcept;

}  // namespace theia::runtime
