
#pragma once

#include <vector>
#include <string>
#include <queue>

extern "C" {
    #include "backward_file_reader.h"
}

using namespace std;

class BackImpMerger {
    int _rank;
    int _num_solvers;
    vector<struct back_file_reader*> _bfrs;
    priority_queue<pair<u64,int>> _Q;

public:
    BackImpMerger() = default;
    BackImpMerger(vector<string> file_paths, u64 capacity, int rank, int num_solvers);
    ~BackImpMerger() = default;

    pair<u64,int> next();
    void free_Q();

};
