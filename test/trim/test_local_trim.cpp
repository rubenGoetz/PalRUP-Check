
// End-to-end tests of the trimming pipeline on tiny hand-written proofs:
// palrup_extract_imports -> palrup_redistribute_trim -> palrup_local_trim (MPI).
// Like test_full_run, the binaries are called from the build directory.
// Each scenario checks which add ('a') and import ('i') lines survive per
// fragment; generated delete lines are ignored.

#include <iostream>
#include <fstream>
#include <filesystem>
#include <string>
#include <vector>
#include <utility>
#include <cmath>
#include <cstdlib>

extern "C" {
    #include "../test_utils.h"
}

#define NUM_SOLVERS 2
#define TEST_DIR "Testing/local_trim"

typedef std::vector<std::pair<char, long>> lines_t;

// ---------------------------------------------------------------------------
// Writing and reading fragments
// ---------------------------------------------------------------------------

static void put_vbl(std::vector<u8> &out, long x) {
    u64 tmp = x < 0 ? (u64)(-x) : (u64)x;
    tmp = 2 * tmp + (x < 0);
    while (tmp & ~127UL) {
        out.push_back((u8)((tmp & 127UL) | 128));
        tmp >>= 7;
    }
    out.push_back((u8)tmp);
}

static long get_vbl(const std::vector<u8> &in, size_t &pos) {
    u64 tmp = 0, coefficient = 1;
    while (in.at(pos) & 128) {
        tmp += coefficient * (in[pos++] & 127);
        coefficient *= 128;
    }
    tmp += coefficient * in.at(pos++);
    return tmp % 2 ? -(long)((tmp - 1) / 2) : (long)(tmp / 2);
}

struct Fragment {
    std::vector<u8> data;

    Fragment& imp(long id, std::vector<int> lits) {
        data.push_back('i');
        put_vbl(data, id);
        for (int l : lits) put_vbl(data, l);
        put_vbl(data, 0);
        data.push_back(0);
        return *this;
    }
    Fragment& add(long id, std::vector<int> lits, std::vector<long> hints) {
        data.push_back('a');
        put_vbl(data, id);
        for (int l : lits) put_vbl(data, l);
        put_vbl(data, 0);
        for (long h : hints) put_vbl(data, h);
        put_vbl(data, 0);
        data.push_back(0);
        return *this;
    }
    Fragment& del(std::vector<long> ids) {
        data.push_back('d');
        for (long i : ids) put_vbl(data, i);
        put_vbl(data, 0);
        data.push_back(0);
        return *this;
    }
};

// Returns the ('a'|'i', id) sequence of a fragment, skipping delete lines.
static lines_t parse_lines(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<u8> in((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    lines_t lines;
    size_t pos = 0;
    while (pos < in.size()) {
        char c = in[pos++];
        if (c == 'd') {
            while (get_vbl(in, pos));
        } else if (c == 'i') {
            lines.push_back({c, get_vbl(in, pos)});
            while (get_vbl(in, pos));
        } else if (c == 'a') {
            lines.push_back({c, get_vbl(in, pos)});
            while (get_vbl(in, pos));   // literals
            while (get_vbl(in, pos));   // hints
        } else {
            lines.push_back({'?', (long)c});
            break;
        }
        pos++;  // line terminating 0
    }
    return lines;
}

static std::string to_string(const lines_t &lines) {
    std::string s;
    for (auto &l : lines) s += std::string(" ") + l.first + std::to_string(l.second);
    return s.empty() ? " (none)" : s;
}

// ---------------------------------------------------------------------------
// Running the pipeline
// ---------------------------------------------------------------------------

static int failures = 0;

static bool run(const std::string &cmd) {
    int res = system(cmd.c_str());
    do_assert(!res);
    return res == 0;
}

// Runs extraction, redistribution and local trim on the given fragments and
// compares the remaining add/import lines with the expectation per fragment.
static void check_scenario(const std::string &name,
                           const std::vector<Fragment> &fragments,
                           const std::vector<lines_t> &expected) {
    std::cout << "   * " << name << std::endl;
    const std::string dir = TEST_DIR "/" + name;
    const std::string proof = dir + "/proof";
    const std::string working = dir + "/working";
    const int root = (int)std::ceil(std::sqrt((double)NUM_SOLVERS));
    const int comm_size = root * root;

    std::filesystem::remove_all(dir);
    for (int pal = 0; pal < comm_size; pal++)
        std::filesystem::create_directories(working + "/" + std::to_string(pal / root) + "/" + std::to_string(pal));
    for (int pal = 0; pal < NUM_SOLVERS; pal++) {
        std::string frag_dir = proof + "/" + std::to_string(pal / root) + "/" + std::to_string(pal);
        std::filesystem::create_directories(frag_dir);
        std::ofstream f(frag_dir + "/out.palrup", std::ios::binary);
        f.write(reinterpret_cast<const char*>(fragments[pal].data.data()), fragments[pal].data.size());
    }

    bool ok = true;
    for (int pal = 0; pal < NUM_SOLVERS && ok; pal++)
        ok &= run("./palrup_extract_imports -palrup-path=" + proof + " -working-path=" + working
                  + " -num-solvers=" + std::to_string(NUM_SOLVERS) + " -pal-id=" + std::to_string(pal) + " >/dev/null");
    for (int pal = 0; pal < comm_size && ok; pal++)
        ok &= run("./palrup_redistribute_trim -working-path=" + working
                  + " -num-solvers=" + std::to_string(NUM_SOLVERS) + " -pal-id=" + std::to_string(pal) + " >/dev/null");
    // timeout: a wrong number of messages lets a producer wait forever
    if (ok)
        ok &= run("timeout 60 mpiexec -n " + std::to_string(NUM_SOLVERS) + " --oversubscribe ./palrup_local_trim "
                  + proof + " " + working + " >/dev/null 2>&1");

    bool pipeline_ok = ok;
    for (int pal = 0; pal < NUM_SOLVERS && pipeline_ok; pal++) {
        std::string trimmed = proof + "/" + std::to_string(pal / root) + "/" + std::to_string(pal) + "/out.palrup.trim";
        lines_t got = parse_lines(trimmed);
        if (got != expected[pal]) {
            std::cout << "     fragment " << pal << ": expected" << to_string(expected[pal])
                      << ", got" << to_string(got) << std::endl;
            ok = false;
        }
    }

    if (!ok) failures++;
}

// ---------------------------------------------------------------------------
// Scenarios
//
// Two solvers; clause id % 2 is the producing solver. Ids 1..10 are clauses of
// the original formula. Solver 0 always derives the empty clause.
// ---------------------------------------------------------------------------

// Every clause is imported at most once per fragment.
static void test_single_imports() {
    Fragment s1;
    s1.add(11, {1}, {1, 2})                 // used by solver 0
      .add(13, {2}, {3});                   // imported by solver 0 but not used
    Fragment s0;
    s0.imp(11, {1})
      .imp(13, {2})
      .add(12, {}, {11, 4});                // empty clause
    check_scenario("single_imports", {s0, s1},
                   { {{'i', 11}, {'a', 12}},
                     {{'a', 11}} });
}

// A clause is imported several times but never used.
static void test_repeated_import_unused() {
    Fragment s1;
    s1.add(11, {1}, {1})
      .add(13, {2}, {2});
    Fragment s0;
    s0.imp(11, {1})
      .del({11})
      .imp(11, {1})
      .imp(13, {2})
      .add(12, {}, {13, 3});                // empty clause, does not use 11
    check_scenario("repeated_import_unused", {s0, s1},
                   { {{'i', 13}, {'a', 12}},
                     {{'a', 13}} });
}

// A clause is imported several times and every import is used.
static void test_repeated_import_all_used() {
    Fragment s1;
    s1.add(11, {1}, {1});
    Fragment s0;
    s0.imp(11, {1})
      .add(12, {3}, {11})                   // uses first import of 11
      .del({11})
      .imp(11, {1})
      .add(14, {}, {11, 12});               // empty clause, uses second import of 11
    check_scenario("repeated_import_all_used", {s0, s1},
                   { {{'i', 11}, {'a', 12}, {'i', 11}, {'a', 14}},
                     {{'a', 11}} });
}

// A clause is imported twice; only the first import is used.
// The later, unused import line must not take the proxy entry of the first one.
static void test_repeated_import_first_used() {
    Fragment s1;
    s1.add(11, {1}, {1});
    Fragment s0;
    s0.imp(11, {1})                         // used by 12
      .add(12, {3}, {11})
      .del({11})
      .imp(11, {1})                         // never used
      .add(14, {}, {12, 4});                // empty clause
    check_scenario("repeated_import_first_used", {s0, s1},
                   { {{'i', 11}, {'a', 12}, {'a', 14}},
                     {{'a', 11}} });
}

/* The following scenarios produce the proxy [11, 11, 13] for solver 0.
 * Reading the proxy backwards for the import of 13 also reads one entry of 11,
 * so the two entries of 11 are read in different calls of fetch_used_imports.
 * The repetition of 11 must still be detected.
 */

// First import of 11 used by an unneeded clause, second import by the empty clause.
static void test_split_duplicate_first_unneeded() {
    Fragment s1;
    s1.add(11, {1}, {1})
      .add(13, {3}, {3});
    Fragment s0;
    s0.imp(11, {1})
      .add(12, {5}, {11})                   // not needed
      .del({11})
      .imp(11, {1})
      .imp(13, {3})
      .add(14, {}, {11, 13});               // empty clause
    check_scenario("split_duplicate_first_unneeded", {s0, s1},
                   { {{'i', 11}, {'i', 13}, {'a', 14}},
                     {{'a', 11}, {'a', 13}} });
}

// Both imports of 11 are used by needed clauses.
static void test_split_duplicate_both_needed() {
    Fragment s1;
    s1.add(11, {1}, {1})
      .add(13, {3}, {3});
    Fragment s0;
    s0.imp(11, {1})
      .add(12, {5}, {11})
      .del({11})
      .imp(11, {1})
      .imp(13, {3})
      .add(14, {}, {11, 13, 12});           // empty clause
    check_scenario("split_duplicate_both_needed", {s0, s1},
                   { {{'i', 11}, {'a', 12}, {'i', 11}, {'i', 13}, {'a', 14}},
                     {{'a', 11}, {'a', 13}} });
}

// Both imports of 11 are used only by unneeded clauses.
// The producer of 11 has to receive two "unused" messages.
static void test_split_duplicate_both_unneeded() {
    Fragment s1;
    s1.add(11, {1}, {1})
      .add(13, {3}, {3});
    Fragment s0;
    s0.imp(11, {1})
      .add(12, {5}, {11})                   // not needed
      .del({11})
      .imp(11, {1})
      .imp(13, {3})
      .add(14, {6}, {11})                   // not needed
      .add(16, {}, {13, 2});                // empty clause
    check_scenario("split_duplicate_both_unneeded", {s0, s1},
                   { {{'i', 13}, {'a', 16}},
                     {{'a', 13}} });
}

int main(int argc, char const *argv[]) {
    UNUSED(argc);
    UNUSED(argv);

    std::cout << "** test trimming of (repeated) imports" << std::endl;
    test_single_imports();
    test_repeated_import_unused();
    test_repeated_import_all_used();
    test_repeated_import_first_used();
    test_split_duplicate_first_unneeded();
    test_split_duplicate_both_needed();
    test_split_duplicate_both_unneeded();

    if (failures) {
        std::cout << "** " << failures << " scenario(s) failed" << std::endl;
        do_assert(failures == 0);
    } else std::cout << "** wrap up tests" << std::endl;

    return 0;
}
