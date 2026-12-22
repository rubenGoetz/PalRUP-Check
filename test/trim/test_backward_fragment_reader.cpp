// Unit tests for BackwardFragmentReader.
//
// Format of a fragment (numbers are variable byte length encoded, a value x is
// stored as 2*|x| + (x < 0)):
//   addition: 'a' id lits 0 hints 0 0
//   import:   'i' id lits 0 0
//   deletion: 'd' hints 0 0
// Additions must have at least one hint, imports must not have a hint part,
// deletions have only one part, and all ids are larger than 0.
//
// The reader reports errors with abort(). Every case therefore runs in a forked
// child, so that one failing case does not hide the results of the others.
//
// Asserts are off in release builds, so results can depend on the build type.

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../src/trim/backward_fragment_reader.hpp"

extern "C" {
    #include "../test_utils.h"
}

using Reader = BackwardFragmentReader::BackwardFragmentReader;
using Bytes = std::vector<uint8_t>;

#ifdef NDEBUG
#define TEST_DIR "Testing/backward_fragment_reader"
#else
#define TEST_DIR "Testing/backward_fragment_reader_asserts"
#endif
#define FRAGMENT_PATH TEST_DIR "/out.palrup"
#define DEFAULT_BUFFER (1 << 16)
#define TIMEOUT_SECONDS 20
#define MSG_CAP 512

static int failures = 0;
static char* child_msg;     // shared with the children

// ---------------------------------------------------------------------------
// Building fragments
// ---------------------------------------------------------------------------

struct Line {
    char type;
    uint64_t id;
    std::vector<int> lits;
    std::vector<uint64_t> hints;
};

static Line add(uint64_t id, std::vector<int> lits, std::vector<uint64_t> hints) {
    return {'a', id, lits, hints};
}
static Line import(uint64_t id, std::vector<int> lits) { return {'i', id, lits, {}}; }
static Line del(std::vector<uint64_t> hints) { return {'d', 0, {}, hints}; }

static void put_vbl(Bytes &out, uint64_t v) {
    while (v > 127) {
        out.push_back((v & 127) | 128);
        v >>= 7;
    }
    out.push_back(v);
}
static uint64_t encode_lit(int lit) {
    return 2 * (uint64_t)std::abs((long)lit) + (lit < 0);
}

static Bytes encode(const Line &line) {
    Bytes out;
    out.push_back(line.type);
    if (line.type != 'd') {
        put_vbl(out, 2 * line.id);
        for (int lit : line.lits) put_vbl(out, encode_lit(lit));
        out.push_back(0);
    }
    if (line.type != 'i') {
        for (uint64_t hint : line.hints) put_vbl(out, 2 * hint);
        out.push_back(0);
    }
    out.push_back(0);
    return out;
}
static Bytes encode(const std::vector<Line> &lines) {
    Bytes out;
    for (const Line &line : lines) {
        Bytes bytes = encode(line);
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
    return out;
}
static Bytes concat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes &part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

// A line needs its own bytes plus the line end in front of it in the buffer.
static int min_buffer(const std::vector<Line> &lines) {
    size_t longest = 0;
    for (const Line &line : lines) longest = std::max(longest, encode(line).size());
    return longest + 2;
}

static void write_fragment(const Bytes &bytes) {
    std::ofstream f(FRAGMENT_PATH, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

// ---------------------------------------------------------------------------
// Running cases in a child
// ---------------------------------------------------------------------------

// Leaves the child and reports a failure.
[[noreturn]] static void child_fail(const std::string &msg) {
    snprintf(child_msg, MSG_CAP, "%s", msg.c_str());
    _exit(1);
}

// Returns the wait status of a child that runs body.
static int run_child(const std::function<void()> &body) {
    child_msg[0] = 0;
    std::cout.flush();
    fflush(stdout);
    pid_t pid = fork();
    do_assert(pid >= 0);
    if (!pid) {
        struct rlimit no_core = {0, 0};
        setrlimit(RLIMIT_CORE, &no_core);
        prctl(PR_SET_DUMPABLE, 0);     // core handlers behind a pipe ignore the limit
        int null_fd = open("/dev/null", O_WRONLY);
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        alarm(TIMEOUT_SECONDS);
        body();
        _exit(0);
    }
    int status;
    do_assert(waitpid(pid, &status, 0) == pid);
    return status;
}

static std::string describe(int status) {
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (sig == SIGABRT) return "reader aborted";
        if (sig == SIGALRM) return "timeout";
        return std::string("killed by signal: ") + strsignal(sig);
    }
    return WEXITSTATUS(status) ? child_msg : "ran without error";
}

static void report(const std::string &name, bool ok, const std::string &why) {
    std::cout << "   * " << name << (ok ? ": ok" : ": FAILED (" + why + ")") << std::endl;
    if (!ok) failures++;
}

// Compares count numbers and the terminating 0 behind them.
template <typename T, typename F>
static void check_numbers(const uint8_t* ptr, const std::vector<T> &expected, F enc,
                          const std::string &what) {
    if (!ptr) child_fail(what + " is a nullptr");
    Bytes bytes;
    for (const T &x : expected) put_vbl(bytes, enc(x));
    for (size_t i = 0; i < bytes.size(); i++)
        if (ptr[i] != bytes[i])
            child_fail(what + ": wrong byte " + std::to_string(i));
    if (ptr[bytes.size()] != 0) child_fail(what + ": terminating 0 is missing");
}

// Reads the file at FRAGMENT_PATH and compares it with lines. Runs in a child.
static void read_and_compare(const std::vector<Line> &lines, int buffer_size) {
    Reader reader(FRAGMENT_PATH, buffer_size);
    for (size_t i = lines.size(); i-- > 0;) {
        const Line &want = lines[i];
        std::string ctx = "buffer " + std::to_string(buffer_size) + ", line " + std::to_string(i);
        snprintf(child_msg, MSG_CAP, "%s", ctx.c_str());    // for aborts
        if (reader.eof()) child_fail(ctx + ": eof too early");
        const auto &got = reader.next();
        if ((char)got.type != want.type)
            child_fail(ctx + ": type " + std::to_string((int)got.type) + ", expected " + want.type);
        if (want.type != 'd') {
            if (got.id != want.id)
                child_fail(ctx + ": id " + std::to_string(got.id) + ", expected "
                           + std::to_string(want.id));
            check_numbers(got.lits, want.lits, encode_lit, ctx + ": lits");
        }
        if (want.type != 'i')
            check_numbers(got.hints, want.hints, [](uint64_t h) { return 2 * h; }, ctx + ": hints");
    }
    if (!reader.eof()) child_fail("buffer " + std::to_string(buffer_size) + ": eof not reached");
}

// The fragment has to be read correctly with all given buffer sizes.
static void expect_lines(const std::string &name, const std::vector<Line> &lines,
                         const std::vector<int> &buffer_sizes = {DEFAULT_BUFFER}) {
    write_fragment(encode(lines));
    int status = run_child([&] {
        for (int size : buffer_sizes) read_and_compare(lines, size);
    });
    std::string why = describe(status);
    if (WIFSIGNALED(status)) why += std::string(" at ") + child_msg;
    report(name, status == 0, why);
}

// Buffer sizes from the smallest possible one to the whole file.
static std::vector<int> all_buffer_sizes(const std::vector<Line> &lines) {
    std::vector<int> sizes;
    int last = std::max((int)encode(lines).size(), min_buffer(lines)) + 2;
    for (int size = min_buffer(lines); size <= last; size++) sizes.push_back(size);
    return sizes;
}

static void read_all(int buffer_size) {
    Reader reader(FRAGMENT_PATH, buffer_size);
    while (!reader.eof()) reader.next();
}

// The reader has to abort. Any other end (no error, segfault, endless loop) is
// a failure.
static void expect_abort(const std::string &name, const Bytes &bytes,
                         int buffer_size = DEFAULT_BUFFER) {
    write_fragment(bytes);
    int status = run_child([&] { read_all(buffer_size); });
    report(name, WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
           "not caught, " + describe(status));
}

// ---------------------------------------------------------------------------
// General case
// ---------------------------------------------------------------------------

static const std::vector<Line> MIXED = {
    import(101, {1, -2, 3}),
    add(102, {-4, 500}, {7, 101}),
    del({7}),
    add(106, {9}, {102, 3, 4}),
    import(90000, {-70000, 70000}),
    del({101, 102, 90000}),
    add(90002, {}, {106, 90000}),
};

static void test_general() {
    std::cout << "** general" << std::endl;
    expect_lines("single addition", {add(10, {1, -2}, {3, 4})});
    expect_lines("single import", {import(10, {1, -2})});
    expect_lines("single deletion", {del({3, 4})});
    expect_lines("mixed lines", MIXED);
    expect_lines("empty clause", {add(10, {1}, {2}), add(11, {}, {10, 3})});
    expect_lines("deletion without hints", {del({}), del({}), import(12, {3})});

    const int max_lit = 1073741823;                 // 2*lit still fits into an int
    const uint64_t max_id = (uint64_t)1 << 62;
    expect_lines("large numbers", {add(max_id - 1, {max_lit, -max_lit}, {max_id - 2, 1}),
                                   import(max_id, {-max_lit}), del({max_id})});

    // values at the borders between encoding lengths
    std::vector<Line> borders;
    for (uint64_t v : {63, 64, 8191, 8192, 1048575, 1048576})
        borders.push_back(add(v, {(int)v, -(int)v}, {v, v + 1}));
    expect_lines("encoding length borders", borders);
}

static void test_random() {
    std::mt19937_64 rng(42);
    int failures_before = failures;
    int cases = 0;
    for (; cases < 300 && failures == failures_before; cases++) {
        std::vector<Line> lines;
        int n = 1 + rng() % 80;
        for (int i = 0; i < n; i++) {
            Line line = {"aid"[rng() % 3], 0, {}, {}};
            if (line.type != 'd') {
                line.id = 1 + (rng() >> (4 + rng() % 58));
                for (int k = rng() % 8; k > 0; k--)
                    line.lits.push_back((rng() % 2 ? 1 : -1) * (int)(1 + rng() % 100000));
            }
            if (line.type != 'i')
                for (int k = 1 + rng() % 8; k > 0; k--)
                    line.hints.push_back(1 + (rng() >> (4 + rng() % 58)));
            lines.push_back(line);
        }
        int smallest = min_buffer(lines);
        std::vector<int> sizes = {smallest, smallest + (int)(rng() % 50), 4 * smallest, DEFAULT_BUFFER};
        write_fragment(encode(lines));
        int status = run_child([&] { for (int size : sizes) read_and_compare(lines, size); });
        if (status) {
            std::string why = describe(status);
            if (WIFSIGNALED(status)) why += std::string(" at ") + child_msg;
            report("random fragment " + std::to_string(cases), false, why);
        }
    }
    if (failures == failures_before)
        report(std::to_string(cases) + " random fragments", true, "");
}

// ---------------------------------------------------------------------------
// Regressions
// ---------------------------------------------------------------------------

static void test_regressions() {
    std::cout << "** regressions" << std::endl;

    // Zeros split by a chunk boundary, scans that end at the start of the
    // buffer, partial last chunk.
    expect_lines("chunk boundary at every byte", MIXED, all_buffer_sizes(MIXED));

    // The buffer is still more than half full when it is refilled, so source
    // and destination of the shift overlap.
    std::vector<int> many_lits;
    for (int i = 1; i <= 100; i++) many_lits.push_back(i);
    std::vector<Line> overlap = {import(5, {1}), add(200, many_lits, {5, 6}), del({5})};
    expect_lines("refill with overlapping shift", overlap, all_buffer_sizes(overlap));

    // The refill happens between finding the hints and finding the line start.
    std::vector<uint64_t> many_hints;
    for (int i = 1; i <= 100; i++) many_hints.push_back(i);
    std::vector<Line> hints = {import(5, {1}), add(200, many_lits, many_hints), import(7, {2})};
    expect_lines("refill between hints and line start", hints, all_buffer_sizes(hints));

    // Only the last chunk is smaller than the buffer.
    std::vector<Line> repeated;
    for (int i = 1; i <= 200; i++) repeated.push_back(add(i, {i, -i}, {(uint64_t)i}));
    expect_lines("many refills", repeated, {min_buffer(repeated), 50, 64, 100, 1000});

    // 50, 'a', 'i' and 'd' as parts of numbers must not be taken for line types.
    // 2*50 == 'd', -48 is stored as 'a', -52 as 'i'.
    std::vector<Line> type_bytes = {add(50, {50, -48, -52}, {50, 50}), del({50, 50}),
                                    import(50, {-48, -52, 50}), add(51, {-48}, {50})};
    expect_lines("numbers that look like line types", type_bytes, all_buffer_sizes(type_bytes));

    // eof() must not depend on uninitialized members.
    write_fragment(encode(MIXED));
    int status = run_child([] {
        alignas(Reader) static unsigned char memory[sizeof(Reader)];
        memset(memory, 0xff, sizeof(memory));
        Reader* reader = new (memory) Reader(FRAGMENT_PATH, DEFAULT_BUFFER);
        if (reader->eof()) child_fail("eof before the first line");
    });
    report("eof before the first line", status == 0, describe(status));
}

// ---------------------------------------------------------------------------
// Malformed fragments
// ---------------------------------------------------------------------------

static void test_malformed() {
    std::cout << "** malformed fragments" << std::endl;
    const Bytes good = encode({import(10, {1, 2}), add(11, {3}, {10})});
    const Bytes valid_add = encode(add(20, {5}, {11}));

    // A reader that aborts on valid lines would pass all cases below, so they
    // say nothing unless the valid parts can be read.
    int failures_before = failures;
    expect_lines("control: valid fragment",
                 {import(10, {1, 2}), add(11, {3}, {10}), add(20, {5}, {11})});
    if (failures != failures_before) {
        std::cout << "   * remaining malformed cases skipped, control failed" << std::endl;
        return;
    }

    std::filesystem::remove(FRAGMENT_PATH);
    int status = run_child([] { read_all(DEFAULT_BUFFER); });
    report("missing file", WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
           "not caught, " + describe(status));

    // An abort and "no lines" are both fine for an empty file.
    write_fragment({});
    status = run_child([] { read_all(DEFAULT_BUFFER); });
    report("empty file", status == 0,
           describe(status));

    // file end
    expect_abort("only one byte", {0});
    expect_abort("only a line end", {0, 0});
    expect_abort("last 0 is missing", Bytes(good.begin(), good.end() - 1));
    expect_abort("line end is missing", Bytes(good.begin(), good.end() - 2));

    // file start
    expect_abort("first type is missing", Bytes(good.begin() + 1, good.end()));
    expect_abort("file starts with a line end", concat({{0, 0}, good}));

    // line types
    expect_abort("unknown type in first line", concat({{'x', 20, 2, 0, 0}, good}));
    expect_abort("unknown type in middle line", concat({good, {'x', 20, 2, 0, 0}, valid_add}));
    expect_abort("unknown type in last line", concat({good, {'x', 20, 2, 0, 0}}));

    // additions need hints
    const Bytes no_hints = encode(add(20, {1}, {}));
    expect_abort("addition without hints, first line", concat({no_hints, valid_add}));
    expect_abort("addition without hints, middle line", concat({good, no_hints, valid_add}));
    expect_abort("addition without hints, last line", concat({good, no_hints}));
    expect_abort("empty clause without hints", concat({good, encode(add(20, {}, {})), valid_add}));
    expect_abort("addition without hint part", concat({good, {'a', 40, 2, 0, 0}, valid_add}));
    expect_abort("addition with three parts", concat({good, {'a', 40, 2, 0, 4, 0, 6, 0, 0}, valid_add}));

    // imports have no hint part, not even an empty one
    expect_abort("import with hints", concat({good, {'i', 40, 2, 0, 4, 0, 0}, valid_add}));
    expect_abort("import with empty hint part", concat({good, {'i', 40, 2, 0, 0, 0}, valid_add}));

    // deletions have one part
    expect_abort("deletion with two parts", concat({good, {'d', 20, 0, 4, 0, 0}, valid_add}));
    expect_abort("deletion with empty second part", concat({good, {'d', 20, 0, 0, 0}, valid_add}));

    expect_abort("single 0 between lines", concat({Bytes(good.begin(), good.end() - 1), valid_add}));

    // ids are larger than 0
    expect_abort("id 0 in addition", concat({good, encode(add(0, {1}, {10})), valid_add}));
    expect_abort("id 0 in import", concat({good, encode(import(0, {1})), valid_add}));
    expect_abort("id 0 in addition of empty clause", concat({good, encode(add(0, {}, {10})), valid_add}));
    expect_abort("id 0 in import of empty clause", concat({good, encode(import(0, {})), valid_add}));
    //expect_abort("negative id in addition", concat({good, {'a', 41, 2, 0, 20, 0, 0}, valid_add}));
    //expect_abort("negative id in import", concat({good, {'i', 41, 2, 0, 0}, valid_add}));

    // The line does not fit into the buffer.
    std::vector<Line> long_line = {import(1, {1}), import(2, std::vector<int>(200, 5)), import(3, {1})};
    expect_abort("line longer than the buffer", encode(long_line), 64);
}

int main() {
    std::filesystem::create_directories(TEST_DIR);
    child_msg = static_cast<char*>(mmap(nullptr, MSG_CAP, PROT_READ | PROT_WRITE,
                                        MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    do_assert(child_msg != MAP_FAILED);

    test_general();
    test_random();
    test_regressions();
    test_malformed();

    std::cout << "** " << failures << " case(s) failed" << std::endl;
    return failures ? 1 : 0;
}
