
#include "backward_import_merger.hpp"

extern "C" {
    #include <stdio.h>
}

BackImpMerger::BackImpMerger(vector<string> file_paths, u64 capacity, int rank, int num_solvers) :
    _rank(rank),
    _num_solvers(num_solvers),
    _bfrs(vector<struct back_file_reader*>(0)),
    _Q(priority_queue<pair<u64,int>>()) {
    int i = 0;
    for (string file_path : file_paths) {
        FILE* file = fopen(file_path.c_str(), "rb");
        if (file) {
            struct back_file_reader* bfr = back_file_reader_init(file, capacity);
            if (!back_file_reader_empty(bfr)) {
                _bfrs.push_back(bfr);
                _Q.push({back_file_reader_ul(bfr), i++});
            }
        }
    }
}

pair<u64,int> BackImpMerger::next() {
    u64 id;
    int i, count;
    
    do {
        if (_Q.empty())
            return {0,0};
        id = _Q.top().first;
        i = _Q.top().second;
        count = 1;
        _Q.pop();

        if (!back_file_reader_empty(_bfrs[i]))
            _Q.push({back_file_reader_ul(_bfrs[i]), i});

        while (_Q.size() > 0 && _Q.top().first == id) {
            i = _Q.top().second;
            count++;
            _Q.pop();
        
            if (!back_file_reader_empty(_bfrs[i]))
                _Q.push({back_file_reader_ul(_bfrs[i]), i});
        }
    } while (id % _num_solvers != _rank);

    return {id, count};
}

void BackImpMerger::free_Q() {
    for (auto bfr : _bfrs)
        back_file_reader_free(bfr);
}
