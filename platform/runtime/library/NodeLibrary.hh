// NodeLibrary: a node that a running process loads from a shared library, and unloads.
//
// The library holds the node and its messages, not the runtime: it uses the runtime of the
// process, so there is one mux, one logger, one trace table. For that the process links
// //platform/runtime:node_library, which keeps the whole runtime and exports it.
//
// The library exports three functions (generated):
//   void* theia_node_load(uint32_t instance, void* host)   nullptr: the node cannot be bound
//   void* theia_node_user(void* loaded)
//   void  theia_node_unload(void* loaded)
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace theia {
namespace runtime {

struct LibraryIds {
    std::string runtime;    // the runtime it was built against
    std::string consumer;   // the consumer's own id, may be empty
};

// The id of the runtime in this process.
const char* runtime_id() noexcept;

// The ids of a library, read from the file: nothing of it is loaded or run. false, with the
// reason in `why`, when the file is not a node library.
bool read_library_ids(const std::string& path, LibraryIds& ids, std::string& why);

class NodeLibrary {
public:
    // Load the library and bring its node up at {its type, instance}. `host` reaches the node
    // before it starts; the runtime does not look at it. Refused, with the reason in `why` and
    // in the log, before any code of the library runs, when it was built against another
    // runtime, or when `consumer_id` is given and is not the library's.
    //
    // open() and the destructor are not for the mux's thread nor for a node's own.
    //
    // The process needs a TipcMux that runs, and a HeartbeatPublisher of its own (a generated
    // main with a reporting node has both). The supervisor watches a process that has joined a
    // group by its pid, and an unloaded node beats no more: without a beat of its own the
    // process would be stopped 3 s later.
    static std::unique_ptr<NodeLibrary> open(const std::string& path, uint32_t instance,
                                             void* host, const std::string& consumer_id,
                                             std::string& why);

    // Takes the node down: its address, its thread, its timers; then closes the library. The
    // file may stay mapped if somebody else in the process has it open too; the node is gone
    // either way.
    ~NodeLibrary();
    NodeLibrary(const NodeLibrary&) = delete;
    NodeLibrary& operator=(const NodeLibrary&) = delete;

    void* user() const { return user_; }                // what the library's load hook returned
    const std::string& path() const { return path_; }

private:
    NodeLibrary() = default;
    std::string path_;
    void*       handle_ = nullptr;
    void*       loaded_ = nullptr;
    void*       user_   = nullptr;
    void      (*unload_)(void*) = nullptr;
};

}  // namespace runtime
}  // namespace theia
