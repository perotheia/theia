// The end of a generated main: the timer service is constructed before the nodes, so the nodes
// are destroyed first. stop() ends the timers before that.
#include "GenServer.hh"
#include "TimerService.hh"
#include "own_net.hh"
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
namespace rt = theia::runtime;
static void nap(int n) { std::this_thread::sleep_for(std::chrono::milliseconds(n)); }

// A runtime without stop() compiles too: its main went on to destroy the nodes.
template <typename T> auto stop(T& t, int) -> decltype(t.stop()) { t.stop(); }
template <typename T> void stop(T&, long) {}

struct St { int n = 0; };
struct Node : rt::GenServer<Node, St> {
    static constexpr const char* kNodeName = "node";
    std::shared_ptr<std::atomic<bool>> gone = std::make_shared<std::atomic<bool>>(false);
    std::atomic<int> infos{0};
    rt::TimerService* timers = nullptr;      // cancels `ref` when it is destroyed
    rt::TimerRef ref;
    int* cancelled = nullptr;
    void handle_info(const char*, St&) { ++infos; }
    ~Node() override {
        if (timers) *cancelled = timers->cancel_timer(ref);
        *gone = true;
    }
};

// What main() destroys between its nodes and the timers: the heartbeats, the mux.
struct Between { ~Between() { nap(200); } };

int main() {
    ::alarm(60);                             // a dead lock ends the test
    const auto after = std::make_shared<std::atomic<int>>(0);

    {   // main()'s order, with timers due while the nodes are destroyed
        rt::TimerService timers;
        Between between;
        auto node = std::make_unique<Node>();     // on the heap, for the sanitizer
        node->start();
        // Of the node, with and without saying so. The flag outlives it: seen without a sanitizer.
        auto touch = [gone = node->gone, after] { if (*gone) ++*after; };
        timers.send_after_lambda(100, touch, node.get());
        timers.send_after_lambda(100, touch);
        timers.send_after(120, *node, "tick");    // the sanitizer's
        node->stop("signal");
        stop(timers, 0);
    }
    CHECK(*after == 0, "%d timers fired for a node that was gone", after->load());

    {   // after stop(): what was pending is gone, with what it held; new ones never fire
        rt::TimerService timers;
        Node node; node.start();
        std::atomic<int> fired{0};
        auto held = std::make_shared<int>(1);
        auto a = timers.send_after_lambda(500, [held, &fired] { ++fired; });
        auto b = timers.send_after(500, node, "x");
        stop(timers, 0);
        CHECK(held.use_count() == 1, "stop() returned and a pending action still exists");
        auto c = timers.send_after_lambda(0, [held, &fired] { ++fired; });
        auto d = timers.send_after(0, node, "x");
        CHECK(held.use_count() == 1, "an action given after stop() is kept");
        CHECK(c.valid() && d.valid(), "a timer made after stop() has no ref");
        nap(600);
        CHECK(fired == 0 && node.infos == 0, "after stop() %d actions and %d messages", fired.load(), node.infos.load());
        for (auto* r : {&a, &b, &c, &d}) {
            const int first = timers.cancel_timer(*r), second = timers.cancel_timer(*r);
            CHECK(first >= 0 && second == -1, "cancel_timer after stop(): %d, then %d", first, second);
        }
        timers.cancel_all(node);
        node.stop();
    }

    {   // a node whose destructor cancels its timer
        int left = -2;
        {
            rt::TimerService timers;
            Node node; node.start();
            node.timers = &timers; node.cancelled = &left;
            node.ref = timers.send_after(60000, node, "late");
            node.stop();
            stop(timers, 0);
        }
        CHECK(left > 0, "cancel_timer in a destructor: %d", left);
    }

    {   // again, and from several threads at a time; the destructor is one more
        rt::TimerService timers;
        std::atomic<bool> in{false}, out{false};
        std::atomic<int> early{0};
        timers.send_after_lambda(0, [&] { in = true; nap(150); out = true; });
        while (!in) nap(1);
        auto end = [&] { stop(timers, 0); if (!out) ++early; };
        std::thread x(end), y(end);
        end();                               // each waits for the timer that is firing
        x.join(); y.join();
        CHECK(early == 0, "%d of 3 stop() returned while a timer was firing", early.load());
        stop(timers, 0);
    }

    {   // a message that is being delivered arrives, whole, before stop() returns
        for (int i = 0; i < 200; ++i) {
            rt::TimerService timers;
            Node node; node.start();
            auto r = timers.send_after(1, node, "x");
            std::this_thread::sleep_for(std::chrono::microseconds(900 + i));
            stop(timers, 0);
            const bool sent = timers.cancel_timer(r) == -1;
            node.stop();                     // handles what is in the mailbox
            CHECK(node.infos == int(sent), "round %d: sent %d, received %d", i, sent, node.infos.load());
        }
    }

    {   // from an action, on the timer thread: it returns (or alarm()), and nothing fires after that action
        rt::TimerService timers;
        std::atomic<int> late{0};
        std::atomic<bool> in{false}, go{false}, out{false};
        timers.send_after_lambda(0, [&] {
            stop(timers, 0);
            timers.send_after_lambda(0, [&] { ++late; });
            in = true;
            while (!go) nap(1);
            out = true;
        });
        timers.send_after_lambda(20, [&] { ++late; });
        while (!in) nap(1);
        std::thread opener([&] { nap(100); go = true; });
        stop(timers, 0);                     // this one waits for the action
        CHECK(out, "stop() did not wait for the action that had called it before");
        opener.join(); nap(50);
        CHECK(late == 0, "%d timers fired after a stop() on the timer thread", late.load());
    }

    {   // from an action while another thread waits in stop()
        rt::TimerService timers;
        std::atomic<bool> in{false}, out{false};
        timers.send_after_lambda(0, [&] { in = true; nap(100); stop(timers, 0); out = true; });
        while (!in) nap(1);
        stop(timers, 0);
        CHECK(out, "stop() returned before the action");
    }

    {   // from an action, and then only the destructor
        std::atomic<bool> in{false}, out{false};
        {
            rt::TimerService timers;
            timers.send_after_lambda(0, [&] { in = true; stop(timers, 0); nap(50); out = true; });
            while (!in) nap(1);
        }
        CHECK(out, "the destructor did not wait for the action");
    }

    return done();
}
