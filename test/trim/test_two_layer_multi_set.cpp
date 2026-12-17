// Unit tests for TwoLayerMultiSet<T> (src/trim/two_layer_set.cpp).
//
// The multiset is only observable through find(), so multiplicities are
// checked by erasing an element repeatedly: an element added n times has to be
// found after each of the first n-1 erasures and not after the n-th.
// Every test runs with several element types; u64 is the main use case.

#include <iostream>
#include <string>
#include <vector>
#include <unordered_map>
#include <random>
#include <limits>
#include <functional>
#include <cstdint>

#include "../../src/trim/two_layer_multi_set.hpp"

extern "C" {
    #include "../test_utils.h"
}

static int failures = 0;

static void check(bool cond, const std::string &msg) {
    if (!cond) {
        failures++;
        std::cout << "     FAILED: " << msg << std::endl;
    }
}

// ---------------------------------------------------------------------------
// Element types
// ---------------------------------------------------------------------------

// A user-defined type with its own hash.
struct Point {
    int x, y;
    bool operator==(const Point &o) const { return x == o.x && y == o.y; }
};
template<> struct std::hash<Point> {
    size_t operator()(const Point &p) const {
        return std::hash<long>()(((long)p.x << 32) ^ (unsigned)p.y);
    }
};

// gen<T>(i) maps distinct integers to distinct elements of type T.
template<typename T> T gen(long i);
template<> u64 gen<u64>(long i) { return (u64)i * 0x9E3779B97F4A7C15UL; }   // spread over the whole range
template<> int gen<int>(long i) { return (int)(i % 2 ? -i : i); }           // also negative values
template<> std::string gen<std::string>(long i) { return "id_" + std::to_string(i); }
template<> Point gen<Point>(long i) { return Point{(int)i, (int)(-3 * i)}; }

template<typename T> std::string type_name();
template<> std::string type_name<u64>() { return "u64"; }
template<> std::string type_name<int>() { return "int"; }
template<> std::string type_name<std::string>() { return "std::string"; }
template<> std::string type_name<Point>() { return "Point"; }

template<typename T> std::string show(const T &x) { return std::to_string(x); }
template<> std::string show<std::string>(const std::string &x) { return "\"" + x + "\""; }
template<> std::string show<Point>(const Point &p) {
    return "(" + std::to_string(p.x) + "," + std::to_string(p.y) + ")";
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Erases elem n times via erase() and checks that it is found exactly while
// copies remain. Afterwards elem is not in the set.
template<typename T>
static void drain(TwoLayerMultiSet<T> &set, const T &elem, int n, const std::string &ctx) {
    for (int i = n; i > 0; i--) {
        check(set.find(elem), ctx + ": " + show(elem) + " not found with "
                              + std::to_string(i) + " copies left");
        set.erase(elem);
    }
    check(!set.find(elem), ctx + ": " + show(elem) + " still found after erasing all "
                           + std::to_string(n) + " copies");
}

// Same as drain(), but erases via find() + erase_last_found().
template<typename T>
static void drain_last_found(TwoLayerMultiSet<T> &set, const T &elem, int n, const std::string &ctx) {
    for (int i = n; i > 0; i--) {
        bool found = set.find(elem);
        check(found, ctx + ": " + show(elem) + " not found with "
                     + std::to_string(i) + " copies left");
        if (!found) return;     // erase_last_found() requires a successful find()
        set.erase_last_found();
    }
    check(!set.find(elem), ctx + ": " + show(elem) + " still found after erasing all "
                           + std::to_string(n) + " copies");
}

// ---------------------------------------------------------------------------
// Tests (each templated on the element type)
// ---------------------------------------------------------------------------

template<typename T>
static void test_empty() {
    TwoLayerMultiSet<T> set;
    for (long i = 0; i < 100; i++)
        check(!set.find(gen<T>(i)), "empty: found " + show(gen<T>(i)));
}

template<typename T>
static void test_single() {
    TwoLayerMultiSet<T> set;
    T a = gen<T>(1);
    set.insert(a);
    check(set.find(a), "single: added element not found");
    check(!set.find(gen<T>(2)), "single: other element found");
    drain(set, a, 1, "single");
}

template<typename T>
static void test_multiplicity_add() {
    for (int n : {2, 3, 10, 1000}) {
        TwoLayerMultiSet<T> set;
        T a = gen<T>(7);
        for (int i = 0; i < n; i++) set.insert(a);
        drain(set, a, n, "insert x" + std::to_string(n));
    }
}

template<typename T>
static void test_multiplicity_add_repeated() {
    for (int n : {2, 3, 10, 1000}) {
        TwoLayerMultiSet<T> set;
        T a = gen<T>(7);
        set.insert(a);
        for (int i = 1; i < n; i++) set.insert_repeated(a);
        drain(set, a, n, "insert + insert_repeated x" + std::to_string(n - 1));
    }
    // mixing insert and insert_repeated
    TwoLayerMultiSet<T> set;
    T a = gen<T>(8);
    set.insert(a);
    set.insert_repeated(a);
    set.insert(a);
    set.insert_repeated(a);
    drain(set, a, 4, "mixed insert/insert_repeated");
}

template<typename T>
static void test_erase_last_found() {
    for (int n : {1, 2, 5}) {
        TwoLayerMultiSet<T> set;
        T a = gen<T>(3);
        for (int i = 0; i < n; i++) set.insert(a);
        drain_last_found(set, a, n, "erase_last_found x" + std::to_string(n));
    }
    // mixing erase() and erase_last_found()
    TwoLayerMultiSet<T> set;
    T a = gen<T>(4);
    for (int i = 0; i < 4; i++) set.insert(a);
    set.erase(a);
    check(set.find(a), "mixed erase: not found with 3 copies left");
    set.erase_last_found();
    set.erase(a);
    drain_last_found(set, a, 1, "mixed erase");
}

// find() on another element between two finds must not affect which element
// erase_last_found() removes.
template<typename T>
static void test_erase_last_found_after_other_find() {
    TwoLayerMultiSet<T> set;
    T a = gen<T>(10), b = gen<T>(11);
    set.insert(a);
    set.insert(b);
    set.insert(b);
    check(set.find(a), "last found: a not found");
    check(set.find(b), "last found: b not found");
    set.erase_last_found();     // erases one copy of b
    check(set.find(a), "last found: a was erased instead of b");
    drain(set, b, 1, "last found");
    drain(set, a, 1, "last found");
}

template<typename T>
static void test_independent_elements() {
    TwoLayerMultiSet<T> set;
    const int k = 50;
    // element i is added i+1 times
    for (int i = 0; i < k; i++)
        for (int j = 0; j <= i; j++) set.insert(gen<T>(i));
    // drain every other element completely; the rest must be unaffected
    for (int i = 0; i < k; i += 2)
        drain(set, gen<T>(i), i + 1, "independent");
    for (int i = 1; i < k; i += 2)
        drain(set, gen<T>(i), i + 1, "independent (remaining)");
}

template<typename T>
static void test_reinsert() {
    TwoLayerMultiSet<T> set;
    T a = gen<T>(5);
    for (int round = 1; round <= 4; round++) {
        for (int i = 0; i < round; i++) set.insert(a);
        drain(set, a, round, "reinsert round " + std::to_string(round));
    }
}

// erase() of an element that is not in the set must not change anything.
template<typename T>
static void test_erase_absent() {
    // empty set
    TwoLayerMultiSet<T> set;
    for (long i = 0; i < 10; i++) set.erase(gen<T>(i));
    for (long i = 0; i < 10; i++)
        check(!set.find(gen<T>(i)), "erase absent: empty set contains " + show(gen<T>(i)));

    // other elements, also with multiplicities, stay unaffected
    T a = gen<T>(20), b = gen<T>(21), absent = gen<T>(22);
    set.insert(a);
    set.insert(b);
    set.insert(b);
    set.insert(b);
    for (int i = 0; i < 5; i++) set.erase(absent);
    check(!set.find(absent), "erase absent: absent element found");
    drain(set, a, 1, "erase absent (single element)");
    drain(set, b, 3, "erase absent (repeated element)");

    // erasing an element more often than it was added must not leave a
    // negative count: re-adding it once makes it present exactly once
    T c = gen<T>(23);
    set.insert(c);
    set.insert(c);
    for (int i = 0; i < 5; i++) set.erase(c);
    check(!set.find(c), "erase absent: over-erased element found");
    set.insert(c);
    drain(set, c, 1, "erase absent (re-added after over-erasing)");
}

// Random operations compared with a counting map.
template<typename T>
static void test_random(unsigned seed) {
    std::mt19937_64 rng(seed);
    TwoLayerMultiSet<T> set;
    std::unordered_map<long, int> model;     // key of gen<T>() -> multiplicity
    const long universe = 64;
    int failures_before = failures;
    for (int step = 0; step < 20000 && failures == failures_before; step++) {
        long k = rng() % universe;
        T x = gen<T>(k);
        int &cnt = model[k];
        std::string ctx = "random step " + std::to_string(step) + ", " + show(x)
                          + " (count " + std::to_string(cnt) + ")";
        switch (rng() % 5) {
            case 0:
                set.insert(x); cnt++;
                break;
            case 1:
                if (cnt > 0) { set.insert_repeated(x); cnt++; }
                else { set.insert(x); cnt++; }
                break;
            case 2:     // erase() of absent elements must be a no-op
                set.erase(x);
                if (cnt > 0) cnt--;
                break;
            case 3:
                if (set.find(x) != (cnt > 0)) {
                    check(false, ctx + ": find returned " + (cnt > 0 ? "false" : "true"));
                    break;
                }
                if (cnt > 0) { set.erase_last_found(); cnt--; }
                break;
            default:
                check(set.find(x) == (cnt > 0), ctx + ": find returned "
                                                + (cnt > 0 ? "false" : "true"));
        }
    }
    // final state: drain everything that is left
    for (auto &[k, cnt] : model)
        if (failures == failures_before)
            drain(set, gen<T>(k), cnt, "random final");
}

// Values at the edges of the u64 range.
static void test_u64_edge_values() {
    TwoLayerMultiSet<u64> set;
    const u64 vals[] = {0, 1, std::numeric_limits<u64>::max(), (u64)1 << 63};
    for (u64 v : vals) { set.insert(v); set.insert(v); }
    for (u64 v : vals) drain(set, v, 2, "u64 edge values");
}

template<typename T>
static void run_all() {
    std::cout << "   * " << type_name<T>() << std::endl;
    int failures_before = failures;
    test_empty<T>();
    test_single<T>();
    test_multiplicity_add<T>();
    test_multiplicity_add_repeated<T>();
    test_erase_last_found<T>();
    test_erase_last_found_after_other_find<T>();
    test_erase_absent<T>();
    test_independent_elements<T>();
    test_reinsert<T>();
    for (unsigned seed = 1; seed <= 5; seed++) test_random<T>(seed);
}

int main() {
    std::cout << "** test TwoLayerMultiSet" << std::endl;
    run_all<u64>();
    run_all<int>();
    run_all<std::string>();
    run_all<Point>();

    std::cout << "   * u64 edge values" << std::endl;
    int failures_before = failures;
    test_u64_edge_values();

    if (failures)
        std::cout << "** " << failures << " check(s) failed" << std::endl;
    do_assert(failures == 0);
    std::cout << "** Wrap up tests" << std::endl;
    return 0;
}
