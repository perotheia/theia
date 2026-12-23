#include "NodeLibrary.hh"

#include "Clock.hh"
#include "Logger.hh"
#include "MachineInstance.hh"
#include "NodeAffinity.hh"
#include "RuntimeId.hh"
#include "Timer.hh"
#include "TimerService.hh"
#include "TipcMux.hh"
#include "TipcTopology.hh"

#include <dlfcn.h>
#include <elf.h>
#include <link.h>      // ElfW

#include <cstring>
#include <fstream>
#include <vector>

namespace theia {
namespace runtime {

const char* runtime_id() noexcept { return THEIA_RUNTIME_ID; }

bool read_library_ids(const std::string& path, LibraryIds& ids, std::string& why) {
    std::ifstream f(path, std::ios::binary);
    ElfW(Ehdr) eh{};
    if (!f) { why = "cannot open " + path; return false; }
    if (!f.read(reinterpret_cast<char*>(&eh), sizeof eh) ||
        std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != (sizeof(void*) == 8 ? ELFCLASS64 : ELFCLASS32) ||
        eh.e_phentsize != sizeof(ElfW(Phdr))) {
        why = path + " is not a shared library of this machine";
        return false;
    }
    for (unsigned i = 0; i < eh.e_phnum; ++i) {
        ElfW(Phdr) ph{};
        f.seekg(static_cast<std::streamoff>(eh.e_phoff + i * sizeof ph));
        if (!f.read(reinterpret_cast<char*>(&ph), sizeof ph)) break;
        if (ph.p_type != PT_NOTE || ph.p_filesz > 64 * 1024) continue;
        std::vector<char> b(ph.p_filesz);
        f.seekg(static_cast<std::streamoff>(ph.p_offset));
        if (!f.read(b.data(), static_cast<std::streamsize>(b.size()))) break;
        const size_t al = ph.p_align == 8 ? 8 : 4;
        auto up = [al](size_t n) { return (n + al - 1) & ~(al - 1); };
        for (size_t at = 0; at + sizeof(ElfW(Nhdr)) <= b.size();) {
            ElfW(Nhdr) n{};
            std::memcpy(&n, &b[at], sizeof n);
            const size_t name = at + sizeof n, desc = at + up(sizeof n + n.n_namesz);
            if (desc + n.n_descsz > b.size()) break;
            if (n.n_type == kNodeLibraryNoteType && n.n_namesz == 6 &&
                std::memcmp(&b[name], "Theia", 6) == 0) {
                const std::string d(&b[desc], n.n_descsz);
                const size_t zero = d.find('\0');
                if (zero == std::string::npos) break;
                ids.runtime  = d.substr(0, zero);
                ids.consumer = d.c_str() + zero + 1;
                return true;
            }
            at = desc + up(n.n_descsz);
        }
    }
    why = path + " is not a node library: it does not say which runtime it was built against";
    return false;
}

std::unique_ptr<NodeLibrary> NodeLibrary::open(const std::string& path, uint32_t instance,
                                               void* host, const std::string& consumer_id,
                                               std::string& why) {
    auto refuse = [&](const std::string& reason) {
        why = reason;
        process_logger().error("[NodeLibrary] refused: " + reason);
        return nullptr;
    };
    LibraryIds ids;
    std::string reason;
    if (!read_library_ids(path, ids, reason)) return refuse(reason);
    if (ids.runtime != runtime_id())
        return refuse(path + " was built against runtime " + ids.runtime +
                      ", this process has " + runtime_id());
    if (!consumer_id.empty() && ids.consumer != consumer_id)
        return refuse(path + " was built for '" + ids.consumer + "', this process is '" +
                      consumer_id + "'");

    std::unique_ptr<NodeLibrary> l(new NodeLibrary);
    l->path_   = path;
    // LOCAL: two libraries may hold a class of the same name. NOW: a symbol that this process
    // does not export is an error here, not a crash later.
    l->handle_ = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!l->handle_) return refuse(::dlerror());
    auto load   = reinterpret_cast<void* (*)(uint32_t, void*)>(::dlsym(l->handle_, "theia_node_load"));
    auto user   = reinterpret_cast<void* (*)(void*)>(::dlsym(l->handle_, "theia_node_user"));
    auto unload = reinterpret_cast<void (*)(void*)>(::dlsym(l->handle_, "theia_node_unload"));
    if (!load || !user || !unload)
        return refuse(path + " lacks theia_node_load, theia_node_user or theia_node_unload");
    l->loaded_ = load(instance, host);
    if (!l->loaded_)
        return refuse(path + ": its node could not be bound at instance " +
                      std::to_string(instance) + ", see the line before");
    l->unload_ = unload;
    l->user_   = user(l->loaded_);
    process_logger().info("[NodeLibrary] loaded " + path + " at instance " + std::to_string(instance));
    return l;
}

NodeLibrary::~NodeLibrary() {
    if (loaded_) unload_(loaded_);
    if (handle_) ::dlclose(handle_);
    if (loaded_) process_logger().info("[NodeLibrary] unloaded " + path_);
}

}  // namespace runtime
}  // namespace theia

// Never called. A static link keeps only the objects somebody refers to; a library may need any
// of them. One reference into each .cc of the runtime (test_host_exports checks the list).
__attribute__((used)) void theia_keep_whole_runtime() {
    using namespace theia::runtime;
    static const void* volatile keep = &platform_runtime_LogLevelPush_msg;   // runtime.pb.c
    (void)keep;
    (void)MakeSteadyClock();
    (void)MakeThreadTimerFactory();
    (void)process_logger();
    (void)this_node();
    (void)publications(0, 0);
    set_node_tipc_arg(0, nullptr);
    apply_node_affinity(pthread_self(), "", nullptr);
    TipcClient client;
    TimerService timers;
    TipcMux mux;
    mux.start();
}
