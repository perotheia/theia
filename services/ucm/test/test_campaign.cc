// The rules of a campaign: the boards' records in, the campaign's next state out.
#include "impl/campaign.h"

#include <cstdio>

using namespace ara::ucm;

static int failed = 0;
#define CHECK(x, what) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, what); ++failed; } } while (0)

static const std::vector<std::pair<std::string, std::string>> kParts = {{"master-0", "app-2"}, {"zonal-1", "app-2"}};

static json rec(const char* step, const char* result = "", const char* reason = "", int nr = 1, const char* name = "spring") {
    return {{"artifact", "app-2"}, {"campaign", name}, {"try", nr}, {"step", step}, {"result", result}, {"reason", reason}, {"started", 50}};
}
static json fresh(bool go = false) {
    json c = opened(json(), "spring", kParts, {}, 1000);
    if (go) { c["state"] = "go"; }
    return c;
}
static std::string after(json c, const Records& r, int64_t waited = 200, Budget b = {}, const char* word = "", std::string* reason = nullptr) {
    advance(c, r, waited, b, word);
    if (reason) *reason = text(c, "reason");
    return text(c, "state");
}
static bool has(const std::string& s, const char* w) { return s.find(w) != std::string::npos; }

int main() {
    std::string why;
    const json held = rec("checked"), good = rec("done", "good"), back = rec("done", "back", "app does not stay up");

    // open
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", held}}, 200, {}, "go") == "go", "all held: go");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", rec("laying")}}) == "open", "one still lays: wait");
    CHECK(after(fresh(), {{"master-0", held}}) == "open", "one never wrote: wait");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", nullptr}}) == "open", "one has no record: wait");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", rec("checked", "", "", 2)}}) == "open", "the word of another try does not count");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", rec("checked", "", "", 1, "summer")}}) == "open", "nor of another campaign");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", back}}, 200, {}, "", &why) == "back" && has(why, "zonal-1: app does not stay up"), "one failed: all back, and why");
    CHECK(after(fresh(), {{"zonal-1", rec("checking", "", "app does not stay up")}}) == "back", "back as soon as it is known, not when it has gone back");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", held}}) == "open", "nobody said go yet");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", held}}, 200, {}, "go") == "go", "a person says it");
    CHECK(after(fresh(), {{"master-0", held}}, 200, {}, "go") == "open", "a person's go before all hold it changes nothing");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", held}}, 200, {}, "back") == "back", "a person says back");
    CHECK(after(fresh(), {{"master-0", held}}, 1199) == "open", "in time");
    CHECK(after(fresh(), {{"master-0", held}}, 1200, {}, "", &why) == "back" && has(why, "zonal-1") && !has(why, "master-0"), "the time is over; the silent board is named");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", held}}, 1200, {}, "", &why) == "back" && has(why, "nobody said go"), "nobody said go");
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", held}}, 9000, {}, "go") == "go", "UCM was away and all hold: go");

    // a board that holds and is not heard of
    {
        const Records both = {{"master-0", held}, {"zonal-1", held}};
        json x = fresh();
        CHECK(!advance(x, both, 200, {}, "", "", {{"zonal-1", 20}}), "it holds up the go");
        CHECK(!advance(x, both, 200, {}, "go", "", {{"zonal-1", 20}}), "also a granted one");
        CHECK(advance(x, both, 1200, {}, "", "", {{"zonal-1", 20}}) && text(x, "state") == "back" && has(text(x, "reason"), "zonal-1 held and was not heard of"), "over: named, and as what");
        Pulses p;
        p.look("z", true, 0, 100);
        CHECK(p.silent(100).count("z") == 1, "it never asked: not there");
        p.look("z", true, 7, 102);
        CHECK(p.silent(102).empty() && p.silent(117).empty(), "it asked: there, for 15 s");
        CHECK(p.silent(118).at("z") == 16, "and then not");
        p.look("z", true, 7, 119);
        CHECK(p.silent(119).at("z") == 17, "the same value again is no sign");
        p.look("z", true, 0, 119);
        CHECK(p.silent(119).at("z") == 17, "nor a record without one");
        p.look("z", true, 3, 120);
        CHECK(p.silent(120).empty(), "any change is one, also backwards: its clock was set");
        p.look("z", false, 0, 121);
        p.look("z", true, 3, 122);
        CHECK(p.silent(122).count("z") == 1, "a new hold counts from its own first change");
        CHECK(ready(x = fresh(), both, {}) && !ready(x, both, {{"zonal-1", 20}}) && !ready(x, {{"master-0", held}}, {}), "ready: all hold and are there");
        CHECK(!ready(fresh(true), both, {}), "the go was said");
        Pulses two;
        const auto ask = [&](int64_t t, bool m, bool z) { if (m) two.look("m", true, t, t); if (z) two.look("z", true, t, t); };
        ask(10, true, true);
        ask(12, true, true);
        CHECK(!two.all_after(12) && two.all_after(11), "of the same second: may be from before");
        Pulses once;
        once.look("z", true, 5, 20);
        CHECK(!once.all_after(10), "found, not heard: its sign may be old");
        Wish w;
        CHECK(!w.granted(true, false, two, 13) && !w.open(), "nobody wants it");
        CHECK(!w.granted(true, true, two, 13) && w.open(), "wanted: what was heard before does not count");
        ask(15, true, false);
        CHECK(!w.granted(true, false, two, 15), "one has shown itself, the other not");
        ask(17, false, true);
        CHECK(w.granted(true, false, two, 17), "both: the wish holds, it is said once");
        CHECK(!w.granted(false, false, two, 18) && !w.open(), "one fell silent: the wish is over");
        CHECK(!w.granted(true, false, two, 19), "and is to be said again");
        Pulses q;
        q.look("z", true, 9, 500);
        CHECK(q.silent(500).count("z") == 1, "UCM was started anew: what it finds may be old");
    }

    // a board that runs its release already: a broken vehicle is made whole
    {
        json runs = rec("done", "good"), was = rec("done", "back", "power");
        runs["runs"] = "app-2";
        was["runs"] = "app-1";
        const Records r = {{"master-0", runs}, {"zonal-1", was}};
        CHECK(refuse(json(), kParts, r).empty(), "one of two changes: enough");
        CHECK(refuse(json(), {{"zonal-1", "app-2"}}, r).empty(), "one board, and it changes");
        CHECK(has(refuse(json(), {{"master-0", "app-2"}}, r), "already") && has(refuse(json(), {{"master-0", "app-2"}, {"zonal-1", "app-1"}}, r), "already"), "nothing changes");
        json x = opened(json(), "mend", kParts, r, 1000);
        json now = rec("checked", "", "", 1, "mend");
        now["started"] = 70;
        CHECK(after(x, r) == "open", "the other has not begun");
        CHECK(after(x, {{"master-0", runs}, {"zonal-1", now}}, 200, {}, "go") == "go", "the one that changes holds: go");
        x["state"] = "go";
        json done = now, gone = now;
        done["step"] = gone["step"] = "done"; done["result"] = "good"; gone["result"] = "back"; gone["reason"] = "again";
        CHECK(after(x, {{"master-0", runs}, {"zonal-1", done}}) == "done", "whole again");
        CHECK(after(x, {{"master-0", runs}, {"zonal-1", gone}}, 200, {}, "", &why) == "back" && !has(why, "kept by"), "it went back: nothing of this update stays, so not broken by it");
    }

    // a refusal before the board looked at the campaign
    json early = {{"artifact", "app-2"}, {"campaign", ""}, {"step", "done"}, {"result", "refused"}, {"reason", "damaged"}, {"started", 60}};
    CHECK(after(fresh(), {{"zonal-1", early}}, 200, {}, "", &why) == "back" && has(why, "damaged"), "a refusal of a broken archive counts");
    json c = opened(json(), "spring", kParts, {{"zonal-1", early}}, 1000);
    CHECK(after(c, {{"zonal-1", early}}) == "open", "the same record from before the opening does not");

    json other = {{"artifact", "app-2"}, {"campaign", ""}, {"step", "done"}, {"result", "good"}, {"started", 60}};
    CHECK(after(fresh(), {{"master-0", held}, {"zonal-1", other}}) == "open", "a good that names no campaign is no word");
    CHECK(after(fresh(true), {{"master-0", good}, {"zonal-1", other}}) == "go", "nor after the go");

    // go stands until every board has said its own word
    CHECK(after(fresh(true), {{"master-0", good}, {"zonal-1", held}}) == "go", "one has not committed: go stands");
    CHECK(after(fresh(true), {{"master-0", good}, {"zonal-1", good}}) == "done", "all kept it");
    CHECK(after(fresh(true), {{"master-0", held}, {"zonal-1", back}}) == "go", "one went back, one not heard: go stands");
    CHECK(after(fresh(true), {{"master-0", good}, {"zonal-1", back}}, 200, {}, "", &why) == "broken" && has(why, "zonal-1:") && has(why, "kept by master-0"), "kept and not kept: broken, both named");
    CHECK(after(fresh(true), {{"master-0", back}, {"zonal-1", back}}) == "back", "all went back after the go");
    CHECK(after(fresh(true), {{"master-0", good}, {"zonal-1", held}}, 2099) == "go", "in time");
    CHECK(after(fresh(true), {{"master-0", good}, {"zonal-1", held}}, 2100, {}, "", &why) == "broken" && has(why, "not heard of since the go: zonal-1"), "silent after the go: broken, named");
    CHECK(after(fresh(true), {{"master-0", held}, {"zonal-1", held}}, 200, {}, "back") == "go", "no way back after the go");
    for (const char* s : {"done", "back", "broken"}) {
        json o = fresh();
        o["state"] = s;
        CHECK(after(o, {{"master-0", held}, {"zonal-1", held}}, 9000) == s, "what is over stays over");
    }

    // opening
    const json idle = {{"artifact", "app-1"}, {"step", "done"}, {"runs", "app-1"}};
    const Records two = {{"master-0", idle}, {"zonal-1", idle}};
    CHECK(refuse(json(), kParts, two).empty(), "may be opened");
    CHECK(has(refuse(json(), kParts, {{"master-0", idle}}), "no board 'zonal-1'"), "a name nobody has");
    CHECK(has(refuse(json(), kParts, {{"master-0", idle}, {"zonal-1", nullptr}}), "no board 'zonal-1'"), "a name nobody has written under");
    CHECK(has(refuse(fresh(), kParts, {}), "not over") && has(refuse(fresh(true), kParts, {}), "'go'"), "one at a time");
    CHECK(!refuse(json(), {}, two).empty(), "no board");
    CHECK(has(refuse(json(), {{"master-0", "app-2"}, {"master-0", "app-2"}}, two), "twice"), "a board twice");
    CHECK(!refuse(json(), {{"", "app-2"}, {"zonal-1", "app-2"}}, {}).empty(), "a board without a name");
    CHECK(!refuse(json(), {{"master-0", ""}, {"zonal-1", "app-2"}}, {}).empty(), "a board without a release");
    CHECK(has(refuse(json(), kParts, {{"master-0", idle}, {"zonal-1", held}}), "in the middle"), "a board in the middle of an update");
    CHECK(refuse(json(), kParts, {{"master-0", idle}, {"zonal-1", back}}).empty(), "a board that went back may try again");
    json over = fresh();
    over["state"] = "back";
    CHECK(refuse(over, kParts, two).empty() && number(opened(over, "spring", kParts, {}, 5), "try") == 2, "the same name again: the next try");
    CHECK(number(opened(over, "summer", kParts, {}, 5), "try") == 2, "another name: the number runs on");
    c = opened(json(), "spring", kParts, {{"master-0", held}, {"zonal-1", held}}, 1000);
    CHECK(after(c, {{"master-0", held}, {"zonal-1", held}}) == "open", "records from before the opening are no word, whatever they name");

    // what came from outside is not trusted to have the right types
    CHECK(after(fresh(), {{"master-0", json::array()}, {"zonal-1", {{"artifact", 5}, {"try", "x"}}}}) == "open", "odd records are no word");
    CHECK(!advance(over = json(), {}, 1, {}), "no campaign, nothing to do");

    std::printf(failed ? "%d FAILED\n" : "all passed\n", failed);
    return failed != 0;
}
