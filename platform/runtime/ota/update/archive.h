// The payload's archive, read by ourselves: it is untrusted input to a program that runs as root.
#pragma once
#include <string>

namespace theia::update {

// `file` (.tar, .tar.gz, .tar.zst) into the folder `into`, which is there and empty. Taken are plain files
// and folders with a relative name that has no ".."; links, devices and anything else refuse the whole
// archive, and with into == "" it is only judged. Owner and time come from this process, of the mode only
// "may be run". Throws std::runtime_error with the reason.
void unpack(const std::string& file, const std::string& into);

}  // namespace theia::update
