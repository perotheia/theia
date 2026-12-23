// node_host: loads and unloads node libraries on command, one line each on standard input:
//   load PATH INSTANCE [CONSUMER_ID]
//   unload INSTANCE
// and answers each with one line: "loaded N", "refused N: <why>", "unloaded N in M ms".
#include "HeartbeatPublisher.hh"
#include "NodeLibrary.hh"
#include "TimerService.hh"
#include "TipcMux.hh"

#include <chrono>
#include <iostream>
#include <map>
#include <sstream>

namespace rt = theia::runtime;

int main() {
    rt::TimerService timers;
    rt::set_process_timers(&timers);
    rt::TipcMux mux;
    rt::set_process_mux(&mux);
    mux.start();
    // The supervisor watches every process that is in a group, by its pid. A node that is
    // unloaded beats no more, so the process has a beat of its own.
    rt::HeartbeatPublisher beat("node_host");
    if (beat.open()) beat.start(1000);

    std::map<uint32_t, std::unique_ptr<rt::NodeLibrary>> loaded;
    for (std::string line; std::getline(std::cin, line);) {
        std::istringstream in(line);
        std::string verb, path, consumer, why;
        uint32_t id = 0;
        in >> verb;
        if (verb == "load" && in >> path >> id) {
            in >> consumer;
            if (loaded.count(id)) { std::cout << "refused " << id << ": already loaded here" << std::endl; continue; }
            auto l = rt::NodeLibrary::open(path, id, nullptr, consumer, why);
            if (l) { loaded[id] = std::move(l); std::cout << "loaded " << id << std::endl; }
            else std::cout << "refused " << id << ": " << why << std::endl;
        } else if (verb == "unload" && in >> id) {
            const auto t = std::chrono::steady_clock::now();
            const bool was = loaded.erase(id);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
            if (was) std::cout << "unloaded " << id << " in " << ms << " ms" << std::endl;
            else std::cout << "refused " << id << ": not loaded" << std::endl;
        } else if (!verb.empty()) {
            std::cout << "refused: load PATH INSTANCE [CONSUMER_ID] | unload INSTANCE" << std::endl;
        }
    }
    loaded.clear();
    mux.stop();
    rt::set_process_timers(nullptr);
}
