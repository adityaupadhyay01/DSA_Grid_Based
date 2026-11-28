#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <cmath>
#include "grid.hpp"
#include "astar.hpp"
#include "open_list.hpp"
#include "scenario.hpp"
#include "smooth.hpp"
#include "planner.hpp"

static int failures = 0;

static void check(bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++failures;
}

// An independent check on smoothing: instead of walking cells the way
// route::line_clear does, sample points along the segment and look at which
// cell each one is inside. Samples that land exactly on a cell border belong
// to two cells at once and are skipped.
static bool sampled_clear(const Grid& g, int a, int b) {
    const double x0 = g.x_of(a), y0 = g.y_of(a), x1 = g.x_of(b), y1 = g.y_of(b);
    const double len = std::sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
    const int steps = static_cast<int>(len * 50) + 1;
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / steps;
        const double fx = x0 + (x1 - x0) * t + 0.5, fy = y0 + (y1 - y0) * t + 0.5;
        if (std::fabs(fx - std::round(fx)) < 1e-6 || std::fabs(fy - std::round(fy)) < 1e-6)
            continue;
        if (g.blocked(static_cast<int>(std::floor(fx)), static_cast<int>(std::floor(fy))))
            return false;
    }
    return true;
}

int main() {
    std::printf("Test 1: empty 10x10 grid, corner to corner\n");
    {
        Grid g(10, 10);
        int s = g.index(0, 0), t = g.index(9, 9);
        // Pure diagonal: 9 diagonal steps = 9 * 1414 = 12726
        BinaryHeapOpenList h;
        auto r = astar(g, s, t, h);
        check(r.found, "path found");
        check(r.path_cost == 9 * COST_DIAGONAL, "cost is 9 diagonal steps (12726)");
        // Counts are printed with %lu and a cast, not %zu: MinGW's printf is
        // msvcrt's, which does not know %zu. They are far below its range.
        std::printf("       cost=%d expansions=%lu\n", r.path_cost,
                    static_cast<unsigned long>(r.expansions));
    }

    std::printf("\nTest 2: all three structures agree on 50 random maps\n");
    {
        int mismatches = 0, cost_mismatch = 0;
        for (int t = 0; t < 50; ++t) {
            Grid g(40, 40);
            int s = g.index(0, 0), gl = g.index(39, 39);
            g.randomise(0.25, 7000 + t, s, gl);

            UnsortedArrayOpenList a; BinaryHeapOpenList b; BucketQueueOpenList c;
            auto ra = astar(g, s, gl, a);
            auto rb = astar(g, s, gl, b);
            auto rc = astar(g, s, gl, c);

            if (ra.found != rb.found || rb.found != rc.found) ++mismatches;
            if (ra.found && (ra.path_cost != rb.path_cost || rb.path_cost != rc.path_cost))
                ++cost_mismatch;
        }
        check(mismatches == 0,   "all three agree on reachability");
        check(cost_mismatch == 0, "all three return the same optimal cost");
    }

    std::printf("\nTest 3: obstacles are respected\n");
    {
        Grid g(5, 5);
        int s = g.index(0, 2), t = g.index(4, 2);
        for (int y = 0; y < 5; ++y) g.set_blocked(2, y, true);   // full wall
        BinaryHeapOpenList h;
        auto r = astar(g, s, t, h);
        check(!r.found, "no path through a solid wall");
    }

    std::printf("\nTest 4: wall with a gap is routed around\n");
    {
        Grid g(5, 5);
        int s = g.index(0, 2), t = g.index(4, 2);
        for (int y = 0; y < 5; ++y) g.set_blocked(2, y, true);
        g.set_blocked(2, 0, false);                              // one opening
        BinaryHeapOpenList h;
        auto r = astar(g, s, t, h);
        check(r.found, "path found through the gap");
        bool clean = true;
        for (int c : r.path) if (g.blocked(c)) clean = false;
        check(clean, "path contains no blocked cell");
    }

    std::printf("\nTest 5: heap invariant holds under mixed operations\n");
    {
        BinaryHeapOpenList h;
        int vals[] = {12, 9, 14, 7, 11, 8};
        for (int i = 0; i < 6; ++i) h.insert(i, vals[i]);
        // Extraction must come out in non-decreasing key order: 7,8,9,11,12,14
        int expect[] = {3, 5, 1, 4, 0, 2};
        bool ok = true;
        for (int i = 0; i < 6; ++i) if (h.extract_min() != expect[i]) ok = false;
        check(ok, "extract-min returns 7,8,9,11,12,14 in order");
    }

    std::printf("\nTest 6: bucket queue matches heap ordering\n");
    {
        Grid g(30, 30);
        int s = g.index(0, 0), t = g.index(29, 29);
        g.randomise(0.15, 424242, s, t);
        BinaryHeapOpenList h; BucketQueueOpenList b;
        auto rh = astar(g, s, t, h);
        auto rb = astar(g, s, t, b);
        check(rh.path_cost == rb.path_cost, "identical optimal cost");
        // Expansion counts are NOT expected to match. Both structures are
        // correct, but they break ties among equal-f cells differently: the
        // bucket queue pops LIFO within a bucket, which biases exploration
        // toward recently discovered cells and therefore toward the goal.
        // This is a genuine finding, not a defect, and it is why the report
        // treats tie-breaking as a factor in its own right.
        //
        // Either structure may be the one that expands more, so the
        // difference is taken in floating point. Subtracting the unsigned
        // counts would wrap around to a huge percentage.
        std::printf("       heap: cost=%d exp=%lu | bucket: cost=%d exp=%lu"
                    "  (tie-breaking differs by %.0f%%)\n",
                    rh.path_cost, static_cast<unsigned long>(rh.expansions),
                    rb.path_cost, static_cast<unsigned long>(rb.expansions),
                    100.0 * ((double)rh.expansions - (double)rb.expansions)
                          / (double)rh.expansions);
    }

    std::printf("\nTest 7: the Module 5 heaps agree with the binary heap\n");
    {
        // Four more structures behind the same interface. If any of them
        // returns cells out of order the route cost changes, so one cross-check
        // covers correctness for all of them at once.
        int cost_mismatch = 0, reach_mismatch = 0;
        for (int t = 0; t < 30; ++t) {
            Grid g(50, 50);
            int s = g.index(0, 0), gl = g.index(49, 49);
            g.randomise(0.22, 9100 + t, s, gl);

            BinaryHeapOpenList    ref;   auto rr = astar(g, s, gl, ref);
            FourAryHeapOpenList   four;  auto r4 = astar(g, s, gl, four);
            BinomialHeapOpenList  binom; auto rb = astar(g, s, gl, binom);
            FibonacciHeapOpenList fib;   auto rf = astar(g, s, gl, fib);

            if (rr.found != r4.found || rr.found != rb.found || rr.found != rf.found)
                ++reach_mismatch;
            if (rr.found && (rr.path_cost != r4.path_cost ||
                             rr.path_cost != rb.path_cost ||
                             rr.path_cost != rf.path_cost))
                ++cost_mismatch;
        }
        check(reach_mismatch == 0, "4-ary, binomial and Fibonacci agree on reachability");
        check(cost_mismatch == 0,  "all four heaps return the same optimal cost");
    }

    std::printf("\nTest 8: each Module 5 heap drains in sorted order\n");
    {
        const int keys[] = {41, 7, 93, 18, 55, 2, 77, 30, 64, 11};
        const int want[] = {2, 7, 11, 18, 30, 41, 55, 64, 77, 93};

        FourAryHeapOpenList   four;
        BinomialHeapOpenList  binom;
        FibonacciHeapOpenList fib;
        for (int i = 0; i < 10; ++i) {
            four.insert(keys[i], keys[i]);
            binom.insert(keys[i], keys[i]);
            fib.insert(keys[i], keys[i]);
        }
        bool ok4 = true, okb = true, okf = true;
        for (int i = 0; i < 10; ++i) {
            if (four.extract_min()  != want[i]) ok4 = false;
            if (binom.extract_min() != want[i]) okb = false;
            if (fib.extract_min()   != want[i]) okf = false;
        }
        check(ok4, "4-ary heap returns keys in order");
        check(okb, "binomial heap returns keys in order");
        check(okf, "Fibonacci heap returns keys in order");
    }

    std::printf("\nTest 9: every demo route is reachable and all six structures agree\n");
    {
        // The three hand-built maps that the demo server serves. A demonstration
        // that cannot find a route in front of an audience is worse than no
        // demonstration, so every start/end pair is checked on every build.
        int unreachable = 0, disagreements = 0, pairs = 0;
        for (const auto& sc : scenario::all()) {
            const Grid g = sc.to_grid();
            for (const auto& st : sc.starts) {
                for (const auto& en : sc.ends) {
                    ++pairs;
                    const int s_id = sc.index(st.x, st.y);
                    const int g_id = sc.index(en.x, en.y);

                    int agreed = -1;
                    for (int w = 0; w < planner::structure_count(); ++w) {
                        const auto open = planner::make_open_list(w);
                        const SearchResult r = astar(g, s_id, g_id, *open);
                        if (!r.found) { ++unreachable; break; }
                        if (agreed < 0) agreed = r.path_cost;
                        else if (agreed != r.path_cost) { ++disagreements; break; }
                    }
                }
            }
        }
        std::printf("       %d start/end pairs over %lu maps\n", pairs,
                    static_cast<unsigned long>(scenario::all().size()));
        check(unreachable == 0,   "every demo start reaches every demo delivery point");
        check(disagreements == 0, "all six structures return the same cost on every demo route");
    }

    std::printf("\nTest 10: a demo start or delivery point is never inside an obstacle\n");
    {
        int buried = 0;
        for (const auto& sc : scenario::all()) {
            for (const auto& p : sc.starts)
                if (sc.kind[sc.index(p.x, p.y)] != scenario::FREE) ++buried;
            for (const auto& p : sc.ends)
                if (sc.kind[sc.index(p.x, p.y)] != scenario::FREE) ++buried;
        }
        check(buried == 0, "all 18 demo points stand on open ground");
    }

    std::printf("\nTest 11: a drawn map is validated, then planned like any other\n");
    {
        // 12x12 with a vertical wall of blocked zone at x = 6 and one gap at y = 9.
        std::string cells(12 * 12, '0');
        for (int y = 0; y < 12; ++y) if (y != 9) cells[static_cast<size_t>(y * 12 + 6)] = '5';
        const int from = 0 * 12 + 1, to = 2 * 12 + 10;   // (1,0) -> (10,2)

        const scenario::Scenario sc = planner::custom_scenario(12, 12, cells, from, to);
        const planner::PlanResult pr = planner::plan_on(sc, 0, 0, 1, 1);
        check(pr.found, "a route is found through the gap");

        const Grid g = sc.to_grid();
        BinaryHeapOpenList ref;
        const SearchResult direct = astar(g, from, to, ref);
        check(pr.cost == direct.path_cost, "the facade returns the cost a direct A* call returns");

        bool clean = true;
        for (int c : pr.path) if (g.blocked(c)) clean = false;
        check(clean, "the route avoids every blocked zone");
        check(pr.order.size() == pr.expansions, "the replay order covers every expansion");

        const auto refused = [&](int w, int h, const std::string& c, int a, int b) {
            try { planner::custom_scenario(w, h, c, a, b); }
            catch (const std::invalid_argument&) { return true; }
            return false;
        };
        std::string bad = cells;
        bad[50] = 'x';
        std::string too_high = cells;
        too_high[50] = '6';
        check(refused(12, 12, cells.substr(1), from, to), "a wrong cell count is refused");
        check(refused(12, 12, bad, from, to), "a non-digit cell is refused");
        check(refused(12, 12, too_high, from, to), "a cell kind above 5 is refused");
        check(refused(12, 12, cells, 6, to), "a start inside a wall is refused");
        check(refused(12, 12, cells, from, 6), "an end inside a wall is refused");
        check(refused(12, 12, cells, from, from), "start equal to end is refused");
        check(refused(12, 12, cells, -1, to), "a start outside the map is refused");
        check(refused(12, 12, cells, from, 144), "an end outside the map is refused");
        check(refused(300, 300, std::string(90000, '0'), 0, 1), "an oversized map is refused");
        check(refused(1, 1, "0", 0, 0), "a one-cell map is refused");
    }

    std::printf("\nTest 12: smoothing keeps a route safe and never lengthens it\n");
    {
        int found = 0, bad_ends = 0, longer = 0, more_points = 0, blocked_points = 0, clipped = 0;
        for (int t = 0; t < 200; ++t) {
            Grid g(30, 30);
            const int s = g.index(0, 0), gl = g.index(29, 29);
            g.randomise(0.25, 31000 + t, s, gl);
            BinaryHeapOpenList h;
            const SearchResult r = astar(g, s, gl, h);
            if (!r.found) continue;
            ++found;

            const std::vector<int> path(r.path.rbegin(), r.path.rend());
            const std::vector<int> sm = route::smooth(g, path);

            if (sm.front() != path.front() || sm.back() != path.back()) ++bad_ends;
            if (sm.size() > path.size()) ++more_points;
            if (route::length_scaled(g, sm) > route::length_scaled(g, path)) ++longer;
            for (int c : sm) if (g.blocked(c)) ++blocked_points;
            for (size_t i = 1; i < sm.size(); ++i) {
                const bool adjacent = std::abs(g.x_of(sm[i]) - g.x_of(sm[i - 1])) <= 1 &&
                                      std::abs(g.y_of(sm[i]) - g.y_of(sm[i - 1])) <= 1;
                // Adjacent hops are the original route's own moves; every longer
                // hop must pass an independent sampled check as well.
                if (!adjacent && !sampled_clear(g, sm[i - 1], sm[i])) ++clipped;
            }
        }
        std::printf("       %d of 200 maps had a route\n", found);
        check(found > 100, "enough maps were solvable for the test to mean something");
        check(bad_ends == 0, "smoothing keeps the start and the delivery point");
        check(blocked_points == 0, "no waypoint sits on an obstacle");
        check(clipped == 0, "no straight hop crosses an obstacle (sampled independently)");
        check(longer == 0, "the smoothed line is never longer than the grid route");
        check(more_points == 0, "smoothing never adds waypoints");
    }

    std::printf("\nTest 13: smoothing collapses a clear diagonal and still bends at a gap\n");
    {
        Grid open(10, 10);
        BinaryHeapOpenList h1;
        const SearchResult r1 = astar(open, open.index(0, 0), open.index(9, 9), h1);
        const std::vector<int> p1(r1.path.rbegin(), r1.path.rend());
        const std::vector<int> s1 = route::smooth(open, p1);
        check(p1.size() == 10, "the grid route visits ten cells");
        check(s1.size() == 2, "an unobstructed diagonal collapses to its two ends");

        Grid wall(5, 5);
        for (int y = 0; y < 5; ++y) wall.set_blocked(2, y, true);
        wall.set_blocked(2, 0, false);
        BinaryHeapOpenList h2;
        const SearchResult r2 = astar(wall, wall.index(0, 2), wall.index(4, 2), h2);
        const std::vector<int> p2(r2.path.rbegin(), r2.path.rend());
        const std::vector<int> s2 = route::smooth(wall, p2);
        check(s2.size() >= 3, "a route through a gap keeps at least one bend");
        check(s2.size() <= p2.size(), "and is still no longer in waypoints");

        // A line that threads exactly between two diagonal obstacles clips both.
        Grid pinch(4, 4);
        pinch.set_blocked(0, 0, true);
        pinch.set_blocked(1, 1, true);
        check(!route::line_clear(pinch, pinch.index(0, 1), pinch.index(1, 0)),
              "a hop through a diagonal pinch is refused");
        check(route::line_clear(pinch, pinch.index(0, 3), pinch.index(3, 3)),
              "a hop along an open row is allowed");
    }

    std::printf("\nTest 14: every OPEN list matches a reference under mixed inserts and extracts\n");
    {
        // Test 8 fills each heap and then drains it. A* never does that: it
        // interleaves inserts and extracts, and that is where the mergeable
        // heaps keep their hardest code, merging root lists and consolidating
        // after a partial drain. This replays A*'s pattern at random against a
        // plain multiset of the keys still waiting.
        //
        // Keys follow the rules A* guarantees and the bucket queue relies on:
        // none falls below the last key extracted (or the first key inserted),
        // and none is more than 2C above it. A quarter of them equal that floor
        // exactly, so ties are common, as equal f-values are in a real search.
        // The operation sequence depends only on keys, so every correct
        // structure sees exactly the same one.
        int wrong_key = 0, ghost = 0, wrong_counts = 0;
        for (int w = 0; w < planner::structure_count(); ++w) {
            const auto open = planner::make_open_list(w);
            std::mt19937 rng(20261128u);
            std::multiset<int> waiting;
            std::vector<int> key_of;           // key of each cell id handed out
            std::vector<char> queued;          // whether that cell id is still in
            int floor_key = -1;                // -1 until the first insert
            size_t inserts = 0, extracts = 0;
            bool ok = true;

            const auto extract_one = [&]() {
                if (open->empty()) { ++ghost; return false; }      // ran dry early
                const int cell = open->extract_min();
                ++extracts;
                if (cell < 0 || cell >= static_cast<int>(key_of.size()) || !queued[cell]) {
                    ++ghost;                                        // twice, or never given
                    return false;
                }
                queued[cell] = 0;
                if (key_of[cell] != *waiting.begin()) { ++wrong_key; return false; }
                waiting.erase(waiting.begin());
                floor_key = key_of[cell];
                return true;
            };

            for (int step = 0; step < 20000 && ok; ++step) {
                if (waiting.empty() || rng() % 100 < 55) {
                    const int base = floor_key < 0 ? 0 : floor_key;
                    const int key = rng() % 4 == 0
                        ? base
                        : base + static_cast<int>(rng() % (2 * COST_MAX + 1));
                    if (floor_key < 0) floor_key = key;
                    const int cell = static_cast<int>(key_of.size());
                    key_of.push_back(key);
                    queued.push_back(1);
                    open->insert(cell, key);
                    ++inserts;
                    waiting.insert(key);
                } else {
                    ok = extract_one();
                }
            }
            while (ok && !waiting.empty()) ok = extract_one();
            if (ok && !open->empty()) ++ghost;                      // kept something extra
            if (open->inserts != inserts || open->extracts != extracts) ++wrong_counts;
        }
        check(wrong_key == 0, "all six return a smallest waiting key on every extract");
        check(ghost == 0, "none returns a cell twice, one it was never given, or runs dry early");
        check(wrong_counts == 0, "each structure's insert and extract counters match the operations");
    }

    std::printf("\n%s (%d failure%s)\n",
                failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED",
                failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
