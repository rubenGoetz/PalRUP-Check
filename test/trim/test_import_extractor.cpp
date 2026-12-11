
#include <iostream>
#include <fstream>
#include <filesystem>
#include <ctime>
#include <vector>
#include <algorithm>
#include <random>

#include "../../src/trim/import_extractor.hpp"

extern "C" {
    #include "../test_utils.h"
    #include "../../src/options.h"
}

#define QUEUE_CAP 1000
#define ALPHA 0.5
#define PALRUP_PATH "../proofs/r3unsat_300"
#define WORKING_PATH "Testing/import_extractor_test"

// make ImportExtractor accessable
class ImportExtractorTest {
    ImportExtractor extractor;

    public:
        ImportExtractorTest() {};
        void log_id(u64 id) { extractor.log_id(id); };
        void flush_Q(float alpha, int file_id) { extractor.flush_Q(alpha, file_id); };

        size_t q_size() { return extractor.Qs[0].size(); };
        u64 q_min() { return extractor.Qs[0].top(); };
        u64 q_max() { return extractor.Q_max; };
        u64 file_max_id() { return extractor.file_max_ids[0]; };
        u64 nb_flush_merges() { return extractor.stats.nb_flush_merges; };

        // contents of the temporary out file (flushes the stream first)
        std::vector<u64> peek_file() {
            extractor.out_files[0].flush();
            return read_ids(extractor.file_names[0] + "~");
        };

        static std::vector<u64> read_ids(const std::string &path) {
            std::vector<u64> ids;
            ifstream f(path, ios::binary);
            u64 id;
            while (f.read(reinterpret_cast<char*>(&id), sizeof(u64)))
                ids.push_back(id);
            return ids;
        };
};

// Feeds ids into a fresh ImportExtractor and keeps a reference copy of all ids,
// so the final out file can be compared exactly (as a sorted multiset).
struct MergeRun {
    ImportExtractorTest *ex = new ImportExtractorTest();
    std::vector<u64> ref;

    void log(u64 id) {
        ex->log_id(id);
        ref.push_back(id);
    }

    // explicit flush followed by an invariant check of the out file
    void flush(float alpha) {
        ex->flush_Q(alpha, 0);
        std::vector<u64> file = ex->peek_file();
        do_assert(std::is_sorted(file.begin(), file.end()));
        if (!file.empty())
            do_assert(ex->file_max_id() == file.back());
        if (ex->q_size() > 0)
            do_assert(ex->q_min() >= ex->file_max_id());
    }

    // flushes everything, destroys the extractor and compares the final file with
    // the reference; returns the number of merging flushes
    u64 finish() {
        flush(0);
        do_assert(ex->q_size() == 0);
        u64 merges = ex->nb_flush_merges();
        delete ex;
        ex = nullptr;

        std::vector<u64> file = ImportExtractorTest::read_ids(WORKING_PATH "/0/0/out.palrup_trim_proxy");
        std::sort(ref.begin(), ref.end());
        do_assert(file == ref);
        return merges;
    }
};

// smaller ids than everything in the file -> merge starts at file position 0
static void check_merge_new_minimum() {
    std::cout << "   * merge: new minimum: ";
    MergeRun r;
    for (u64 id = 100; id <= 150; id++) r.log(id);
    r.flush(0);
    r.log(3); r.log(1); r.log(2);
    do_assert(r.finish() == 1);
}

// ids that belong between existing file entries
static void check_merge_middle() {
    std::cout << "   * merge: into middle of file: ";
    MergeRun r;
    for (u64 id = 2; id <= 200; id += 2) r.log(id);
    r.flush(0);
    r.log(51); r.log(77); r.log(101); r.log(250);
    do_assert(r.finish() == 1);
}

// merge point is the last element of the file
static void check_merge_before_last() {
    std::cout << "   * merge: before last file element: ";
    MergeRun r;
    for (u64 id = 10; id <= 500; id += 10) r.log(id);
    r.flush(0);
    r.log(495); r.log(499);
    do_assert(r.finish() == 1);
}

// ids equal to ids already in the file or in Q
static void check_merge_duplicates() {
    std::cout << "   * merge: duplicate ids: ";
    MergeRun r;
    for (u64 id = 10; id <= 60; id += 10) r.log(id);
    r.log(20);
    r.flush(0);
    r.log(20); r.log(30); r.log(30); r.log(60); r.log(60);
    do_assert(r.finish() == 1);
}

// final flush with only a single element in Q that is smaller than the file max
static void check_merge_single_element() {
    std::cout << "   * merge: single element in Q: ";
    MergeRun r;
    for (u64 id = 100; id <= 150; id++) r.log(id);
    r.flush(0);
    r.log(1);
    do_assert(r.finish() == 1);
}

// several partial flushes (alpha = 0.5) with a nearly full Q, as in log_id
static void check_merge_repeated_partial() {
    std::cout << "   * merge: repeated partial flushes: ";
    MergeRun r;
    std::mt19937_64 rng(42);
    const u64 fill = r.ex->q_max() - 3;    // stays below the auto flush in log_id
    for (int round = 0; round < 20; round++) {
        std::uniform_int_distribution<u64> dist(1 + round * 50, 1000 + round * 50);
        while (r.ex->q_size() < fill) r.log(dist(rng));
        r.flush(0.5);
    }
    do_assert(r.finish() > 0);
}

// many ids only via log_id (auto flushes), compared against the reference
static void check_merge_stress(int pattern, u64 seed) {
    std::cout << "   * merge: stress pattern " << pattern << " seed " << seed << ": ";
    MergeRun r;
    std::mt19937_64 rng(seed);
    for (u64 i = 0; i < 20000; i++) {
        u64 id;
        if (pattern == 0) {          // uniformly random
            id = std::uniform_int_distribution<u64>(1, 1000000)(rng);
        } else {                     // mostly increasing with jitter
            long long jitter = std::uniform_int_distribution<long long>(-3000, 3000)(rng);
            long long v = (long long)(i * 10) + jitter;
            id = v < 1 ? 1 : (u64)v;
        }
        r.log(id);
    }
    do_assert(r.finish() > 0);
}

static void test_merge() {
    check_merge_new_minimum();
    check_merge_middle();
    check_merge_before_last();
    check_merge_duplicates();
    check_merge_single_element();
    check_merge_repeated_partial();
    for (u64 seed = 1; seed <= 3; seed++) {
        check_merge_stress(0, seed);
        check_merge_stress(1, seed);
    }
}

static void check_written_file() {
    std::cout << "   * check written file" << std::endl;
    ifstream f;
    f.open(WORKING_PATH "/0/0/out.palrup_trim_proxy", ios::binary);
    u64 id;
    u64 old_id = 0, id_count = 0;
    while (true) {
        f.read(reinterpret_cast<char*>(&id), sizeof(u64));
        if (f.eof())
            break;
        do_assert(old_id <= id);
        id_count++;
        old_id = id;
    }
    do_assert(id_count == QUEUE_CAP);
}

static void check_simple_flush() {
    std::cout << "   * init new ImportExtractor" << std::endl;
    ImportExtractorTest *extractor = new ImportExtractorTest();

    std::cout << "   * fill Q" << std::endl;
    for (size_t i = 0; i < QUEUE_CAP; i++)
        extractor->log_id((u64)std::rand());

    std::cout << "   * flush first half of Q:" << std::endl;
    extractor->flush_Q(0.5, 0);

    std::cout << "   * flush second half of Q: ";
    extractor->flush_Q(0, 0);
    delete extractor;

    check_written_file();
}

static void check_merge_flush() {
    std::cout << "   * init new ImportExtractor" << std::endl;
    ImportExtractorTest *extractor = new ImportExtractorTest();

    std::cout << "   * fill Q" << std::endl;
    for (size_t i = 0; i < QUEUE_CAP - 2; i++)
        extractor->log_id((u64)std::rand());
    extractor->log_id(1000);

    std::cout << "   * flush first half of Q:" << std::endl;
    extractor->flush_Q(0.5, 0);

    std::cout << "   * ensure smaller id than in file" << std::endl;
    extractor->log_id(1);

    std::cout << "   * flush second half of Q: ";
    extractor->flush_Q(0, 0);
    delete extractor;

    check_written_file();
}

static void test_flush_Q() {
    check_simple_flush();
    check_merge_flush();
}

static void init_tests() {
    options_init();
    options.q_size = QUEUE_CAP;
    options.q_alpha = ALPHA;
    options.pal_id = 0;
    options.num_solvers = 1;
    options.palrup_path = PALRUP_PATH;
    options.working_path = WORKING_PATH;

    std::filesystem::create_directories(WORKING_PATH "/0/0");

    std::srand(std::time({}));
}

static void wrap_up_tests() {}

int main(int argc, char const *argv[]) {
    UNUSED(argc);
    UNUSED(argv);

    std::cout << "** init tests" << std::endl;
    init_tests();

    std::cout << "** test ImportExtractor.flush_Q" << std::endl;
    test_flush_Q();

    std::cout << "** test ImportExtractor merge (flush_Q)" << std::endl;
    test_merge();

    std::cout << "** wrap up tests" << std::endl;
    wrap_up_tests();

    return 0;
}

