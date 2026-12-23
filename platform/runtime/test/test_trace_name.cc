// The trace table outlives a node's name: the name of a node in a library goes with the library.
#include "Tracer.hh"
#include "own_net.hh"
#include <cstring>
int main() {
    char name[] = "late_node";
    auto& t = theia::runtime::tracer_for(name);
    std::memset(name, 'X', sizeof name - 1);               // what the unloaded memory holds next
    std::string got;
    theia::runtime::TraceSubmitter::instance().set_test_sink([&](const std::string& r) { got = r; });
    t.enable(true); t.set_reporting(true);
    t.emit(theia::runtime::TraceEvent::Recv, "M", 1, nullptr, 0);
    CHECK(got.find("late_node") != std::string::npos, "the record does not name the node");
    CHECK(std::strcmp(t.node_name(), "late_node") == 0, "node_name() is '%s'", t.node_name());
    return done();
}
