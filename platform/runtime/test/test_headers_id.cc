// The runtime's id (runtime_id.bzl) against library/headers_id.golden. A program refuses a node
// library whose id is another, so a header changed by accident refuses every installed one.
#include "theia_runtime_headers_id.hh"

#include <cstdio>
#include <fstream>
#include <string>

int main(int argc, char** argv) {
    std::ifstream f(argc > 1 ? argv[1] : "");
    std::string golden;
    if (!(f >> golden)) { std::printf("FAIL no golden at %s\n", argc > 1 ? argv[1] : "-"); return 2; }
    const std::string id = THEIA_RUNTIME_HEADERS_ID;
    if (id == golden) { std::printf("headers_id: %s, as the golden\n", id.c_str()); return 0; }
    std::printf(
        "FAIL the runtime's id changed: %s, the golden says %s.\n"
        "A header of the runtime is not what it was (include/*.hh, runtime.pb.h, RuntimeId.hh, nanopb's pb.h).\n"
        "Every node library built against the old id, every installed plugin view, will be refused\n"
        "(\"built against another Theia runtime\").\n"
        "If it is by accident, put the header back, or move what you added to a header not hashed (src/).\n"
        "If it is meant, write %s in platform/runtime/library/headers_id.golden in the same commit,\n"
        "and say in its message that the runtime's id changes and the plugins are to be built again.\n",
        id.c_str(), golden.c_str(), id.c_str());
    return 1;
}
