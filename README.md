# Grid-Based Drone Path Planning Simulation

**Live demo: https://drone-path-planning-ruby.vercel.app/**

DSA-II individual project. B.Tech CSE, 3rd semester, NIET Greater Noida.

A drone crosses a map of square cells and reaches its goal without flying through anything blocked. What this project actually measures is one level below that: how much of a planner's speed comes from the data structure holding its frontier, rather than from the algorithm on top.

## The gap this addresses

My base paper is [Gao, Li and Pang (2026)](https://doi.org/10.1038/s41598-026-45160-6), *Scientific Reports* 16:18275. They report a 46.2 per cent cut in computation time for an A\*-APF planner.

Every result in that paper is a time in seconds. But the paper describes its OPEN list only in words ("the node with the lowest cost is selected for expansion") and never says what structure holds it. Picking the minimum costs O(n) from an array, O(log n) from a heap, or O(1) from a bucket queue. So part of any reported speed could be coming from the structure, and there is no way to tell from the paper.

This project holds A\* fixed and swaps only the OPEN list.

## Repository

```
Implementation/   the code: C++ engine, C++ server, React frontend (see its README)
Documentation/    review reports, brief description, sources
Planning/         design book, build plan, research gap, full project documentation
papers/           the base paper and the supporting survey
index.html        the standalone demo page deployed to Vercel
```

## Build and run

Everything below runs from `Implementation/`.

```bash
cd Implementation
make            # builds the server, the tests and the CLI tools
make test       # 14 engine tests and the JSON reader tests
make bench      # writes engine/results.csv
cd web && npm install && npm run build && cd ..
make serve      # API and frontend together on http://127.0.0.1:8080
python3 engine/scripts/plot.py    # charts from the CSV
```

Or with Docker: `docker build -t drone-planner . && docker run --rm -p 8080:8080 drone-planner`.

Requires g++ with C++17. Built with `-O2`. Comparing an unoptimised build against an optimised one gives a meaningless result, so the flag is fixed in the Makefile and quoted in the report.

## What makes the comparison valid

Everything hangs on one interface:

```cpp
class OpenList {
    virtual void insert(int cell, int f) = 0;
    virtual int  extract_min()           = 0;
    virtual bool empty() const           = 0;
};
```

A\* calls these three and knows nothing about what sits behind them. Swapping the implementation changes no line of the search, so a runtime difference is attributable to the structure and not to two different programs.

Six implementations:

| Class | Insert | Extract-min |
|---|---|---|
| `UnsortedArrayOpenList` | O(1) | O(n) |
| `BinaryHeapOpenList` | O(log n) | O(log n) |
| `BucketQueueOpenList` | O(1) | O(1) amortised |
| `FourAryHeapOpenList` | O(log₄ n) | O(4 log₄ n) |
| `BinomialHeapOpenList` | O(1) amortised | O(log n) |
| `FibonacciHeapOpenList` | O(1) | O(log n) amortised |

The bucket queue works because of a property of grids that general graph algorithms cannot assume: edge weights take exactly two values, 1000 and 1414 after integer scaling. All f-values lie on a bounded integer lattice, and under a consistent heuristic A\* expands in non-decreasing f order, so live keys stay inside a fixed window. Those are Dial's preconditions.

## Results

Measured in C++ at `-O2`, median of repeated runs on seeded maps at 20% obstacle density.

| OPEN list | 64×64 | 128×128 | 256×256 | 128 → 256 |
|---|---|---|---|---|
| Unsorted array | 0.343 ms | 3.321 ms | not run | — |
| **Bucket queue (2C+1)** | **0.058 ms** | **0.250 ms** | **0.866 ms** | 3.5× |
| Binary heap | 0.070 ms | 0.354 ms | 1.424 ms | 4.0× |
| 4-ary heap | 0.075 ms | 0.363 ms | 1.352 ms | 3.7× |
| Binomial heap | 0.152 ms | 0.762 ms | 2.284 ms | 3.0× |
| Fibonacci heap | 0.238 ms | 1.434 ms | 4.386 ms | 3.1× |

Fastest to slowest is a factor of thirteen at 128×128, and all six return the same route cost.

These are wall-clock times on one machine. Re-run `make bench` on yours and the absolute milliseconds will differ; the ranking is the part that holds.

![runtime](Implementation/engine/evidence/runtime.png)

## Findings I did not expect

**The Fibonacci heap is the slowest.** It has the best asymptotic insertion bound of the six and finished last. A Fibonacci heap exists to make decrease-key cheap, and this planner never calls decrease-key: a better `g` reinserts the cell and the stale copy is discarded when it surfaces, which is sound because the octile heuristic is consistent. And both mergeable heaps allocate a pointer-linked node per entry, so the frontier stops being contiguous and the cache stops helping.

**Tie-breaking matters more than I assumed.** On the same map the heap expanded 62 nodes and the bucket queue 32, a 48% difference with identical path cost. Both are correct. They differ because the bucket queue pops LIFO within a bucket, which biases exploration toward recently discovered cells and therefore toward the goal.

**My insert-to-extract estimate was wrong.** I had assumed roughly 8:1, since each expansion generates up to 8 neighbours. Measured it is **1.20:1**. Most neighbours are rejected before insertion: already closed, blocked, or not an improvement on a known `g`.

## A bug the tests caught

The first bucket queue used `C + 1` buckets, taking the Dijkstra bound where a successor key exceeds the current minimum by at most one edge cost. It returned suboptimal paths: 43006 against the heap's 41592 on the same map.

For A\* with a consistent heuristic the bound is twice that:

```
f_v = g_u + c + h_v = f_u − h_u + c + h_v,   and  h_v − h_u ≤ c
⇒ f_v ≤ f_u + 2c
```

At `C + 1` the distant keys aliased onto occupied buckets and cells came out in the wrong order. Fixed to `2C + 1`. Found only because the test suite checks that every structure returns the same cost on 50 random maps; no single-structure test would have caught it.

## The demo

There are two front ends, on purpose.

- **`index.html`** at the repository root is the standalone page deployed to [Vercel](https://drone-path-planning-ruby.vercel.app/). Vercel serves static files and cannot run a compiled binary, so this page carries its own JavaScript A\* and binary heap. **Every measured figure in this README comes from the C++ build, not from the browser.**
- **`Implementation/web/`** is the React + TypeScript frontend served by the C++ server. It does no planning. It asks the server, and the server returns the order in which A\* actually closed its cells; the browser replays that.

Both let you pick one of three fixed maps or draw your own on a 100 × 100 grid with buildings, trees and blocked zones, then explain which algorithms and structures the run used.

The server's API:

```
GET  /api/scenarios                                         the three maps
GET  /api/plan?scenarioId=river&startIndex=0&endIndex=2&structure=1
POST /api/route      { width, height, cells, start, end }   a map the user drew
GET  /api/compare?scenarioId=river&startIndex=0&endIndex=2  all six structures
GET  /health/live · /health/ready
```

One honest wrinkle: on the 40 × 40 demo maps the bucket queue is *not* the fastest, though it is on the 128 × 128 benchmark. Its window is 2C+1 = 2829 buckets whatever the map size, and a search of about a thousand expansions does not pay that setup off. The benchmark maps are where the comparison belongs.

## Tests

```
Test 1   empty grid, corner to corner: cost is exactly 9 diagonal steps (12726)
Test 2   unsorted array, heap and bucket queue agree on cost across 50 random maps
Test 3   no path through a solid wall
Test 4   wall with a gap is routed around, path contains no blocked cell
Test 5   heap extract-min returns 7,8,9,11,12,14 in order
Test 6   bucket queue matches heap cost; expansion difference reported
Test 7   4-ary, binomial and Fibonacci heaps agree with the binary heap
Test 8   each Module 5 heap drains in sorted order
Test 9   all demo routes are reachable and all six structures agree on each
Test 10  no demo start or delivery point sits inside an obstacle
Test 11  a drawn map is validated, then planned like any other
Test 12  smoothing keeps a route safe and never lengthens it
Test 13  smoothing collapses a clear diagonal and still bends at a gap
Test 14  every OPEN list matches a reference under mixed inserts and extracts
```

`make test-api` additionally runs 102 end-to-end checks against a running server, including path traversal attempts against the static file server.

## Why C++ and not Python

The claim is that data-structure choice shows up in measured time. In Python every `int` is a boxed heap object, so an array is an array of pointers scattered across memory, and the cache-locality advantage that makes a flat heap beat a pointer structure becomes unmeasurable. Interpreter overhead of 50–100× per operation would swamp the constant factors being isolated.

Python is used only in `engine/scripts/plot.py`, which reads the CSV after the fact and never touches the measured path.

## Status

Final, 100% of the planned scope: six OPEN-list structures built and measured; the 0/1 Knapsack waypoint selector and the branch and bound tour solver (Units 3 and 4), each paired with a brute-force control; the Unit 5 heaps; a C++ server and React frontend; the hosted demo.

Future work: MovingAI benchmark maps instead of random ones, obstacle-density sweeps, and a three-dimensional grid.

## Me

Aditya Upadhyay
Roll no. 2501330100038, CSE-A, 3rd sem, NIET Greater Noida
Faculty: Mr. Shamshad Ali
SDG 9, Industry, Innovation and Infrastructure
