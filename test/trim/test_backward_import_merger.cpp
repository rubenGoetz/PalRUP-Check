
#include <iostream>
#include <vector>
#include <ctime>
#include <algorithm>
#include <fstream>
#include <filesystem>
#include <map>
#include <random>

#include "../../src/trim/backward_import_merger.hpp"

extern "C" {
    #include "../test_utils.h"
}

#define NUM_IDS_PER_FILE 1000
#define NUM_FILES 5
#define FILE_PREFIX "Testing/backward_import_reader_test"

static void test_next() {
    std::cout << "   * generate ids" << std::endl;
    std::srand(unsigned(std::time(nullptr)));
    std::vector<std::vector<u64>> ids(NUM_FILES, std::vector<u64>(NUM_IDS_PER_FILE));
    for (auto &v : ids) {
        v.front() = 1;  // assure same ID exists in multiple files
        std::generate(v.begin() + 1, v.end() - 5, std::rand);
        // assure some ID exists multiple times
        for (size_t i = NUM_IDS_PER_FILE - 5; i < v.size(); i++)
            v[i] = v[NUM_IDS_PER_FILE - 6];
        std::sort(v.begin(), v.end());
    }

    std::cout << "   * write import files" << std::endl;
    std::vector<std::string> file_paths(0);
    for (int i = 0; i < NUM_FILES; i++) {
        std::ofstream f;
        file_paths.push_back(FILE_PREFIX "_" + to_string(i));
        f.open(file_paths.back(), ios::binary);
        f.write(reinterpret_cast<char*>(ids[i].data()), sizeof(u64) * ids[i].size());
        f.close();
    }

    std::cout << "   * init BackImpMerger" << std::endl; 
    BackImpMerger merger = BackImpMerger(file_paths, 80, 0, 1);
    
    std::cout << "   * check merged sequence" << std::endl;
    u64 imports = 0;
    u64 last_id = -1;
    while (true) {
        auto elem = merger.next();
        if (!elem.first)
            break;
        imports += elem.second;
        do_assert(elem.first < last_id);
        last_id = elem.first;
    }
    do_assert(imports == NUM_FILES * NUM_IDS_PER_FILE);

}

// ---------------------------------------------------------------------------
// Filter and edge cases
// ---------------------------------------------------------------------------

typedef std::vector<std::pair<u64,int>> merged_t;

// Writes each id list (sorted ascending, as produced by the redistribution) to
// its own file. An empty list yields an empty file.
static std::vector<std::string> write_files(const std::string &name,
                                            std::vector<std::vector<u64>> files) {
    std::vector<std::string> paths;
    for (size_t i = 0; i < files.size(); i++) {
        std::sort(files[i].begin(), files[i].end());
        paths.push_back(FILE_PREFIX "_" + name + "_" + std::to_string(i));
        std::ofstream f(paths.back(), ios::binary | ios::trunc);
        f.write(reinterpret_cast<char*>(files[i].data()), sizeof(u64) * files[i].size());
    }
    return paths;
}

// Expected output of next(): ids with id % num_solvers == rank, descending,
// with the number of occurrences over all files.
static merged_t expected(const std::vector<std::vector<u64>> &files, int rank, int num_solvers) {
    std::map<u64, int, std::greater<u64>> counts;
    for (auto &f : files)
        for (u64 id : f)
            if (id % num_solvers == (u64)rank)
                counts[id]++;
    return merged_t(counts.begin(), counts.end());
}

// Runs the merger until it returns {0,0} and checks that it keeps returning
// {0,0} afterwards.
static merged_t run_merger(const std::vector<std::string> &paths, u64 capacity,
                           int rank, int num_solvers) {
    BackImpMerger merger(paths, capacity, rank, num_solvers);
    merged_t out;
    while (true) {
        auto elem = merger.next();
        if (!elem.first) {
            do_assert(elem.second == 0);
            break;
        }
        out.push_back(elem);
    }
    for (int i = 0; i < 3; i++) {
        auto elem = merger.next();
        do_assert(elem.first == 0 && elem.second == 0);
    }
    merger.free_Q();
    return out;
}

// Checks the merger for every rank and a few buffer capacities; also checks
// that the ranks together see every id exactly once.
static void check_all_ranks(const std::string &name,
                            const std::vector<std::vector<u64>> &files,
                            int num_solvers) {
    auto paths = write_files(name, files);
    u64 total = 0;
    for (auto &f : files) total += f.size();

    for (u64 capacity : {8UL, 80UL, 1024UL * 1024}) {
        u64 seen = 0;
        for (int rank = 0; rank < num_solvers; rank++) {
            merged_t out = run_merger(paths, capacity, rank, num_solvers);
            do_assert(out == expected(files, rank, num_solvers));
            for (auto &e : out) seen += e.second;
        }
        do_assert(seen == total);
    }
}

static void test_filter_random() {
    std::cout << "   * filter: random ids, several solver counts" << std::endl;
    std::mt19937_64 rng(1234);
    for (int num_solvers : {1, 2, 4, 7, 16}) {
        std::vector<std::vector<u64>> files(5);
        for (auto &f : files) {
            std::uniform_int_distribution<u64> dist(1, 2000);
            for (int i = 0; i < 300; i++) f.push_back(dist(rng));
        }
        check_all_ranks("random_" + std::to_string(num_solvers), files, num_solvers);
    }
}

static void test_filter_duplicates() {
    std::cout << "   * filter: duplicates within and across files" << std::endl;
    // 4 solvers: 8,12 -> rank 0; 9,13 -> rank 1; 10 -> rank 2; 11 -> rank 3
    std::vector<std::vector<u64>> files = {
        {8, 8, 9, 10, 12, 12, 12},
        {8, 9, 9, 11, 12},
        {9, 10, 11, 13, 13},
    };
    check_all_ranks("dups", files, 4);
    // spot check rank 0 explicitly
    do_assert(expected(files, 0, 4) == merged_t({{12, 4}, {8, 3}}));
}

static void test_filter_foreign_at_ends() {
    std::cout << "   * filter: foreign ids at both ends (queue drained while skipping)" << std::endl;
    // rank 1 of 4 owns 5, 9, 13; the largest and smallest ids belong to others
    std::vector<std::vector<u64>> files = {
        {2, 3, 4, 5, 13, 14, 15, 16},
        {2, 2, 9, 100, 200},
        {3, 4, 7, 300},
    };
    auto paths = write_files("ends", files);
    for (u64 capacity : {8UL, 80UL}) {
        merged_t out = run_merger(paths, capacity, 1, 4);
        do_assert(out == merged_t({{13, 1}, {9, 1}, {5, 1}}));
    }
}

static void test_filter_no_own_ids() {
    std::cout << "   * filter: rank owns none of the ids" << std::endl;
    std::vector<std::vector<u64>> files = { {4, 8, 12}, {16, 20}, {24} };   // all rank 0 of 4
    auto paths = write_files("none_own", files);
    for (int rank = 1; rank < 4; rank++)
        do_assert(run_merger(paths, 80, rank, 4).empty());
    do_assert(run_merger(paths, 80, 0, 4).size() == 6);
}

static void test_empty_files() {
    std::cout << "   * empty files mixed with non-empty files" << std::endl;
    std::vector<std::vector<u64>> files = { {}, {1, 5, 9}, {}, {}, {5, 6}, {} };
    check_all_ranks("mixed_empty", files, 2);

    std::cout << "   * only empty files" << std::endl;
    auto paths = write_files("all_empty", { {}, {}, {} });
    for (int rank = 0; rank < 3; rank++)
        do_assert(run_merger(paths, 80, rank, 3).empty());

    std::cout << "   * no files" << std::endl;
    do_assert(run_merger({}, 80, 0, 1).empty());

    std::cout << "   * non-existing files" << std::endl;
    std::vector<std::string> missing = { FILE_PREFIX "_does_not_exist_0" };
    auto existing = write_files("with_missing", { {3, 6} });
    missing.push_back(existing[0]);
    missing.push_back(FILE_PREFIX "_does_not_exist_1");
    do_assert(run_merger(missing, 80, 0, 3) == merged_t({{6, 1}, {3, 1}}));
}

static void test_single_ids() {
    std::cout << "   * files with a single id" << std::endl;
    check_all_ranks("single", { {7}, {7}, {3} }, 2);
    check_all_ranks("single_one_file", { {42} }, 5);
}

static void test_large_ids() {
    std::cout << "   * large ids near 2^63" << std::endl;
    const u64 big = (1UL << 62);
    check_all_ranks("large", { {big, big + 1, big + 4}, {big + 1, big + 3} }, 4);
}

int main(int argc, char const *argv[]) {
    UNUSED(argc);
    UNUSED(argv);

    std::filesystem::create_directories("Testing");

    std::cout << "** test BackImpMerger.next" << std::endl;
    test_next();

    std::cout << "** test BackImpMerger filter and edge cases" << std::endl;
    test_filter_random();
    test_filter_duplicates();
    test_filter_foreign_at_ends();
    test_filter_no_own_ids();
    test_empty_files();
    test_single_ids();
    test_large_ids();

    return 0;
}

