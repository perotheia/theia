#include "GenServer.hh"

namespace theia {
namespace runtime {

GenServerBase*& this_node() noexcept {
    static thread_local GenServerBase* node = nullptr;
    return node;
}

}  // namespace runtime
}  // namespace theia
