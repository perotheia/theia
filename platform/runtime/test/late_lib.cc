// A node in a library, as the generator will write it (theia-late-nodes, L2).
#include "GenServer.hh"
#include "RuntimeId.hh"
#include "TimerService.hh"
#include "TipcMux.hh"
#include "test_codecs.hh"
#include <cstdlib>
namespace rt = theia::runtime;
using Get = platform_runtime_test_Get;
using GetReply = platform_runtime_test_GetReply;
#ifndef NO_NOTE
THEIA_NODE_LIBRARY_NOTE();
#endif
static const int ran = ::setenv("LATE_LIB_RAN", "1", 1);      // did any code of this library run?

struct St { int* host = nullptr; };
struct Late : rt::GenServer<Late, St> {
    static constexpr const char* kNodeName = "late_lib";
    GetReply handle_call(const Get&, St& s) { GetReply r{}; r.value = ++*s.host; return r; }
};
struct Loaded { Late node; rt::NodeBinding* b = nullptr; void* user = nullptr; };

static void down(Loaded* l) {
    {
        auto u = rt::process_mux()->unbind(l->b);
        l->node.stop_within(500, "unload");
        if (auto* t = rt::process_timers_if_set()) t->cancel_all(l->node);
    }
    delete l;
}
extern "C" void* theia_node_load(uint32_t instance, void* host) {
    auto* l = new Loaded;
    auto* mux = rt::process_mux();
    l->node.state().host = static_cast<int*>(host);
    l->user = host;
    l->node.set_tipc_instance(instance);
    l->b = mux->add_node(l->node, 0xE0020020u, instance);
    mux->register_call<Get, GetReply>(l->b, l->node);
    l->node.start();
    if (mux->open(l->b)) return l;
    down(l);
    return nullptr;
}
extern "C" void* theia_node_user(void* p) { return static_cast<Loaded*>(p)->user; }
extern "C" void theia_node_unload(void* p) { down(static_cast<Loaded*>(p)); }
