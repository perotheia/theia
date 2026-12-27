// The engine itself, in a thread, on a manifest written by the test; no node of the supervisor
// and no TIPC. For the tests of this directory.
#pragma once
#include "runtime.h"

#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>

using supervisor::ExecCommand;
using Op = supervisor::ExecCommand::Op;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s - %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::string worker(const std::string& name, const std::string& sh) {
    return R"({"name":")" + name + R"(","type":"worker","restart":"permanent","shutdown":1000,)"
           R"("start_cmd":["/bin/sh","-c",")" + sh + "\"]}";
}

std::string group(const std::string& name, const std::string& more, const std::string& children) {
    return R"({"name":")" + name + R"(","strategy":"one_for_one","max_restarts":3,"max_seconds":5,)" +
           more + R"("children":[)" + children + "]}";
}

const std::string kStop = R"("on_limit":"stop_group",)";

struct Stack {
    std::unique_ptr<supervisor::Supervisor> sup;
    std::thread loop;
    int rc = -1;

    explicit Stack(const std::string& path, const std::string& tree_dir = "")
        : Stack(path, supervisor::TreeFolder{tree_dir, {0, ::geteuid()}, "", false, {}}) {}
    Stack(const std::string& path, supervisor::TreeFolder folders) {
        sup = std::make_unique<supervisor::Supervisor>(supervisor::load_manifest(path), "/", "m");
        if (!folders.path.empty()) sup->set_tree(std::move(folders), path);
        loop = std::thread([this] { rc = sup->run(); });
    }
    ~Stack() {
        sup->request_shutdown();
        if (loop.joinable()) loop.join();
    }
    supervisor::TreeRow row(const std::string& name) {
        ExecCommand c;
        c.op = Op::GetTree;
        for (auto& r : sup->call(c).tree) if (r.name == name) return r;
        return {};
    }
    uint32_t ask(Op op, const std::string& name) {
        ExecCommand c;
        c.op = op;
        c.name = name;
        return sup->call(c).status;
    }
    bool until(const std::function<bool()>& f) {
        for (int i = 0; i < 100; ++i, std::this_thread::sleep_for(std::chrono::milliseconds(100)))
            if (f()) return true;
        return false;
    }
    bool given_up(const std::string& n) { auto r = row(n); return (r.flags & 4u) && r.state == 0 && r.pid <= 0; }
    bool runs(const std::string& n) { auto r = row(n); return !(r.flags & 4u) && r.state == 2 && r.pid > 0; }
};

}  // namespace
