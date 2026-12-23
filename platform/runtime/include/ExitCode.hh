// Exit codes the supervisor knows a meaning for. There is one.
#pragma once

namespace theia {
namespace runtime {

// The process's TIPC address is served by another process of this machine. The supervisor does
// not restart it: the next one would find the same, until the restart limit takes the whole
// stack down.
constexpr int kExitAddressTaken = 78;

}  // namespace runtime
}  // namespace theia
