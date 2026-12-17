
#pragma once

#include <string>
#include <cassert>

#include "../../lib/tsl/robin_map.h"
#include "../../lib/tsl/robin_set.h"

extern "C" {
    #include "../utils/define.h"
}

// marks imported clauses by storing them in 2 layers of hashtables:
// First layer is a hashset of IDs. If an ID is is marked n times
// it will be marked once in the first layer hashset and n-1 times
// in the second layer hash map. The hashmap stores (ID, n-1) pairs.
template<typename T = u64>
class TwoLayerMultiSet {
    const std::string _label;
    tsl::robin_set<T> _first_layer_set;
    tsl::robin_map<T, unsigned> _second_layer_map;
    tsl::robin_set<T>::iterator _last_found;
    #ifndef NDEBUG
    bool _last_found_valid = false;
    #endif

    struct two_layer_multi_set_stats {
        u64 inserts                 = 0;
        u64 repeated_inserts        = 0;
        u64 deletions               = 0;
        u64 last_found_deletions    = 0;
        u64 look_ups                = 0;
        u64 empty_checks            = 0;

        operator std::string() {
            return _label + "_stats:"
                     " inserts:" + std::to_string(inserts)
                   + " repeated_inserts:" + std::to_string(repeated_inserts)
                   + " deletions:" + std::to_string(deletions)
                   + " last_found_deletions:" + std::to_string(last_found_deletions)
                   + " look_ups:" + std::to_string(look_ups)
                   + " empty_checks:" + std::to_string(empty_checks);
        };

        void set_label(const std::string label) { _label = label; };
        std::string get_label() const { return _label; };

        private:
            std::string _label = "two_layer_multi_set";
    } _stats;

public:
    TwoLayerMultiSet(const std::string label = "two_layer_multi_set") : _label(label) { _stats.set_label(_label); };
    ~TwoLayerMultiSet() = default;

    // Add an element to the set.
    void insert(T elem) {
        #ifndef NDEBUG
        _last_found_valid = false;
        #endif
        auto res = _first_layer_set.insert(elem);
        if (!res.second) insert_repeated(elem);
        _stats.inserts++;
    };

    // Add an element that is known to already exists in the set.
    void insert_repeated(T elem) {
        #ifndef NDEBUG
        _last_found_valid = false;
        #endif
        assert(_first_layer_set.find(elem) != _first_layer_set.end());
        auto res = _second_layer_map.insert({elem, 1});
        if (!res.second)
            res.first.value()++;
        _stats.repeated_inserts++;
    };

    // Erase an element from the set
    void erase(T elem) {
        auto res = _second_layer_map.find(elem);
        if (res == _second_layer_map.end())
            _first_layer_set.erase(elem);
        else if (--res.value() == 0)
            _second_layer_map.erase_fast(res);
        _stats.deletions++;
    };

    // Check whether an element is in the set.
    bool find(T elem) {
        _last_found = _first_layer_set.find(elem);
        if (_last_found != _first_layer_set.end()) {
            #ifndef NDEBUG
            _last_found_valid = true;
            #endif
            return true;
        }
        #ifndef NDEBUG
        _last_found_valid = false;
        #endif
        assert(_second_layer_map.find(elem) == _second_layer_map.end());
        _stats.look_ups++;
        return false;
    };

    // Erases the last element that was found via TwoLayerMultiSet::find().
    // No TwoLayerMultiSet function can be called inbetween find() and erase_last_found().
    // Anything else is undefined behaviour.
    void erase_last_found() {
        assert(_last_found_valid);
        auto res = _second_layer_map.find(*_last_found);
        if (res == _second_layer_map.end())
            _first_layer_set.erase_fast(_last_found);
        else if (--res.value() == 0)
            _second_layer_map.erase_fast(res);
        _stats.last_found_deletions++;
    };

    bool empty() {
        _stats.empty_checks++;
        #ifndef NDEBUG
        bool res = _first_layer_set.empty();
        if (res) assert(_second_layer_map.empty());
        return res;
        #else
        return _first_layer_set.empty();
        #endif
    };

    struct two_layer_multi_set_stats& stats() { return _stats; };

};
