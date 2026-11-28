#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
#include <algorithm>
#include "planner.hpp"

using Clock = std::chrono::steady_clock;

static double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// The whole argument must be the number: "0.2x" is a typo, not 0.2.
static bool parse_double(const char* s, double* out) {
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(s, &end);
    if (end == s || *end != '\0' || errno == ERANGE) return false;
    *out = v;
    return true;
}

static bool parse_int(const char* s, int* out) {
    char* end = nullptr;
    errno = 0;
    const long v = std::strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno == ERANGE || v < INT_MIN || v > INT_MAX) return false;
    *out = static_cast<int>(v);
    return true;
}

int main(int argc, char** argv) {
    // Defaults kept small so a first run finishes quickly. The unsorted array
    // is O(n^2), so raising the size affects it far more than the others.
    std::vector<int> sizes = {64, 128, 256};
    double  density = 0.20;
    int     reps    = 5;
    int     trials  = 10;      // distinct maps per configuration

    // A bad argument used to abort with an uncaught exception, or worse, run:
    // a density of 1.5 blocks every cell and writes a CSV of failed searches.
    const auto usage = [&]() {
        std::fprintf(stderr,
                     "usage: %s [density] [trials]\n"
                     "  density  share of blocked cells, at least 0 and below 1 (default 0.20)\n"
                     "  trials   maps per grid size, at least 1 (default 10)\n",
                     argv[0]);
        return 2;
    };
    if (argc > 3) return usage();
    // Written so that NaN, which compares false with everything, is refused too.
    if (argc > 1 && !(parse_double(argv[1], &density) && density >= 0.0 && density < 1.0))
        return usage();
    if (argc > 2 && !(parse_int(argv[2], &trials) && trials >= 1)) return usage();

    std::printf("structure,grid,density,trial,runtime_ms,expansions,"
                "inserts,extracts,peak_open,path_cost,found\n");

    for (int size : sizes) {
        for (int t = 0; t < trials; ++t) {
            uint32_t seed = 1000u + t;
            Grid grid(size, size);
            int start = grid.index(0, 0);
            int goal  = grid.index(size - 1, size - 1);
            grid.randomise(density, seed, start, goal);

            // The structures come from the planner's own list, the one the server
            // and the tests use, so the CSV cannot label a run with the wrong name.
            for (int w = 0; w < planner::structure_count(); ++w) {
                // Skip the O(n^2) baseline on the largest grid: it dominates
                // total runtime and the trend is already clear by 128x128.
                if (w == 0 && size > 128) continue;

                SearchResult last;
                std::vector<double> times;
                for (int r = 0; r < reps; ++r) {
                    auto open = planner::make_open_list(w);
                    auto t0 = Clock::now();
                    last = astar(grid, start, goal, *open);
                    auto t1 = Clock::now();
                    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                    if (r > 0) times.push_back(ms);     // discard the cold run
                }

                const std::string name = planner::structure_name(w);
                // %lu and a cast, not %zu: MinGW's printf is msvcrt's, which
                // does not know %zu. The counts are far below its range.
                std::printf("%s,%d,%.2f,%d,%.4f,%lu,%lu,%lu,%lu,%d,%d\n",
                            name.c_str(), size, density, t,
                            median(times),
                            static_cast<unsigned long>(last.expansions),
                            static_cast<unsigned long>(last.inserts),
                            static_cast<unsigned long>(last.extracts),
                            static_cast<unsigned long>(last.peak_open),
                            last.path_cost, last.found ? 1 : 0);
                std::fflush(stdout);
            }
        }
    }
    return 0;
}
