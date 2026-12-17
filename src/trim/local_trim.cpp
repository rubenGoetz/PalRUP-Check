
#include <iostream>
#include <filesystem>
#include <assert.h>

#include "local_trim.hpp"
#include "watchdog.hpp"
#include "timer.hpp"

#define MARK (-queue.size() - 1)

vector<string> ProofTrimmer::calc_input_paths() {
    int sqrt = std::ceil(std::sqrt((double) queue.size()));
    vector<string> input_paths(sqrt);
    int column = queue.rank() % sqrt;
    for (size_t i = 0; i < sqrt; i++) {
        int src_id = (i * sqrt) + column;
        input_paths[i] = working_path + "/"
                          + std::to_string(src_id / sqrt) + "/"
                          + std::to_string(src_id)
                          + "/out.palrup_trim_import";
    }
    return input_paths;
}

ProofTrimmer::ProofTrimmer(std::string proof_path, std::string working_path, u64 input_buffer_cap, u64 write_buffer_size) :
    queue(bka::BufferedMessageQueueBuilder<u64>(conf)
            .with_merger(bka::aggregation::AppendMerger())
            .with_splitter(bka::aggregation::NoSplitter())
            .with_buffer_cleaner(bka::aggregation::NoOpCleaner())
            .build()),
    working_path(working_path),
    delete_line(std::vector<u8>(16, 0)),
    write_buffer_cap(write_buffer_size),
    palrup_proxy("palrup_proxy")
    {
        // calculate paths with queue.rank() == MPI-rank == Pal-id
        int sqrt = std::ceil(std::sqrt((double) queue.size()));
        fragment_path = proof_path + "/" 
                        + std::to_string((int)(queue.rank() / sqrt)) + "/"
                        + std::to_string(queue.rank()) + "/out.palrup";
        std::string out_path = fragment_path + ".trim~";
        std::string proxy_path = working_path + "/" 
                                 + std::to_string((int)(queue.rank() / sqrt)) + "/"
                                 + std::to_string(queue.rank()) + "/out.palrup_trim_proxy";
        out_file = fopen(out_path.c_str(), "wb");

        // open proof fragment
        FILE* fragment = fopen(fragment_path.c_str(), "rb");
        COND_ERR(!fragment, "Could not open fragment at %s", fragment_path.c_str());
        proof_fragment = back_file_reader_init(fragment, input_buffer_cap);

        // open trim proxy
        FILE* proxy = fopen(proxy_path.c_str(), "rb");
        COND_ERR(!proxy, "Could not open trim proxy at %s", proxy_path.c_str());
        trim_proxy = back_file_reader_init(proxy, input_buffer_cap);

        importQ = std::move(BackImpMerger(calc_input_paths(), input_buffer_cap, (int)queue.rank(), (int)queue.size()));

        mark_empty_clause(working_path + "/.unsat_found");
        write_buffer.reserve(write_buffer_size);
    }

ProofTrimmer::~ProofTrimmer() {
    palrup_utils_write_objs(write_buffer.data(), 1, write_buffer.size(), out_file);
    reverse_outfile();
    std::fclose(out_file);
    std::rename((fragment_path + ".trim~").c_str(), (fragment_path + ".trim").c_str());
    importQ.free_Q();

    back_file_reader_free(this->proof_fragment);
    back_file_reader_free(this->trim_proxy);
    LOG(std::string(stats).c_str());
    LOG(std::string(WaitTimer::stats).c_str());
    LOG(std::string(palrup_proxy.stats()).c_str());

    assert(palrup_proxy.empty());
    // used_imports may contain some original clauses. We could filter them if we had their number.
    // This would also help with the unsat core calculations.
    //assert(used_imports.empty());
}

vector<char> ProofTrimmer::get_unsat_core(int orig_clauses) {
    vector<char> bit_vec((orig_clauses / 8) + 1, 0);      // TODO: UNHARDCODE
    for (auto it = marked_clauses.begin(); it != marked_clauses.end(); it++) {
        u64 key = it.key();
        if (key <= orig_clauses) {
            assert(it.value() == MARK);
            bit_vec[key / 8] |= 1 << (key % 8);
        }
        assert(key <= orig_clauses ? bit_vec[key / 8] & (1 << key % 8) : true);
    }
    return bit_vec;
}

// data has to be big enough, i.e. at least 10 byte for 64-bit int
static int encode_vbl(void* data, u64 x) {
    char* write_ptr = (char*)data;
    unsigned long tmp = x < 0 ? -x : x;
    tmp = (2 * tmp) + (x < 0);
    while (tmp & (~127UL)) {    // while more than 7 bits remain
        *(write_ptr++) = (char)(tmp & 127UL) | 128;
        tmp >>= 7;
    }
    *(write_ptr++) = (char)tmp;
    return (int)(write_ptr - (char*)data);
}

void ProofTrimmer::trim() {
    // Handle incoming messages
    auto on_message = [&](auto envelope) {
        stats.messages_received++;
        for (auto it = envelope.message.begin(); it != envelope.message.end(); it++) {
            if (*it >> 63) {    // clasue was not used
                u64 id = -(*it);
                if (id >= _last_processed_id)   // trimming has already processed clause
                    continue;
                auto res = marked_clauses.insert({id, -1});
                stats.marked_clauses_inserts++;
                if (!res.second)     // key already exists
                    res.first.value() -= 1;
            } else {    // clause was used
                if (*it >= _last_processed_id)   // trimming has already processed clause
                    continue;

                auto res = marked_clauses.insert({*it, MARK});
                stats.marked_clauses_inserts++;
                if (!res.second)     // key already exists
                    res.first.value() = MARK;
            }
        }
        if (marked_clauses.bucket_count() > stats.marked_clauses_max_buckets)
            stats.marked_clauses_max_buckets = marked_clauses.bucket_count();
    };

    // activate Watchdog
    Watchdog herbert("Herbert", 300);

    // Time trimming procedure
    LabeledTimer trim_timer("Trimming");

    u64 id;
    char c;
    // trim local proof until done
    // TODO: clean this mess up
    while (!back_file_reader_eof(proof_fragment) || !(proof_fragment->read_idx == 0)) {
        herbert.poke();
        stats.read_lines++;

        queue.flush_all_buffers();
        queue.poll_throttled(on_message);
        u64 line_idx = back_file_reader_get_start_line_idx(proof_fragment);
        c = back_file_reader_decode_char(proof_fragment, line_idx);
        switch (c) {
            case TRUSTED_CHK_CLS_DELETE:
                // skip delete lines. deletes will be placed for new hints.
                stats.skipped_delete_lines++;
                break;

            case TRUSTED_CHK_CLS_IMPORT: {
                id = back_file_reader_decode_sl(proof_fragment, line_idx+1);
                assert(id);

                fetch_proxy(id);
                auto mark = marked_clauses.find(id);
                if (mark != marked_clauses.end()) {                 // clasue is marked
                    assert(palrup_proxy.find(id));
                    stats.kept_imp_lines++;
                    queue.post_message_blocking(id,                 // send "used" message
                                                id % queue.size(),
                                                on_message);
                    write_line_backwards(line_idx);
                    marked_clauses.erase_fast(mark);
                    used_imports.erase(id);
                    palrup_proxy.erase(id);
                } else {                                            // clasue is not marked
                    stats.skipped_imp_lines++;
                    if (palrup_proxy.find(id)) {
                        auto used_mark = used_imports.find(id);
                        if (used_mark != used_imports.end()) {
                            queue.post_message_blocking(-id,                    // send "unused" message
                                                         id % queue.size(),
                                                         on_message);
                            used_imports.erase_fast(used_mark);
                            palrup_proxy.erase_last_found();
                        }
                    } else          // import was never used
                        assert(used_imports.find(id) == used_imports.end());
                }

                break;

            } case TRUSTED_CHK_CLS_PRODUCE: {
                id = back_file_reader_decode_sl(proof_fragment, line_idx+1);
                assert(id);
                while (id <= last_importQ_id)
                    mark_next_import();

                auto mark = marked_clauses.find(id);
                if (mark == marked_clauses.end()) {     // Clause was not used by any pal but ..
                    if (expect_empty_clause) {          // .. might be the empty clause
                        u64 tmp_idx = line_idx + 1;
                        while (proof_fragment->buffer->data[tmp_idx++] & 128);     // skip clause id
                        int tmp = back_file_reader_decode_int(proof_fragment, tmp_idx);
                        if (tmp) {  // not the empty clause
                            parse_unused_hints();
                            break;
                        }

                        // write clause
                        stats.kept_add_lines++;
                        snprintf(palrup_utils_msgstr, MSG_LEN, "Found empty clause with id %lu.", id);
                        palrup_utils_log(palrup_utils_msgstr);
                        u64 hint_idx = proof_fragment->read_idx;
                        write_line_backwards(line_idx);
                        proof_fragment->read_idx = hint_idx;

                        // mark hints
                        back_file_reader_vbl_sl(proof_fragment);   // skip 00
                        back_file_reader_vbl_sl(proof_fragment);
                        while (true) {
                            u64 hint = back_file_reader_vbl_sl(proof_fragment);
                            if (hint == 0)
                                break;
                            auto insert_res = marked_clauses.insert({hint, MARK});
                            stats.marked_clauses_inserts++;
                            if (!insert_res.second)     // key already exists
                                insert_res.first.value() = MARK;
                        }
                        if (marked_clauses.bucket_count() > stats.marked_clauses_max_buckets)
                            stats.marked_clauses_max_buckets = marked_clauses.bucket_count();

                        expect_empty_clause = false;
                    } else parse_unused_hints();

                    break;
                }

                // Wait to see if clause was used
                if (mark.value() > 0) {
                    WaitTimer wt;
                    while (mark.value() > 0) {
                        stats.polls_while_waiting++;
                        std::ignore = queue.terminate(on_message);
                        mark = marked_clauses.find(id);
                    }
                    if (mark.value() < 0) WaitTimer::stats.worthwhile_waits++;
                }

                // Clause was imported by other pals but not used by any of them
                if (mark.value() == 0) {
                    parse_unused_hints();
                    break;
                }

                // Clause was marked by self or other pal
                stats.kept_add_lines++;
                marked_clauses.erase_fast(mark);
                u64 hint_idx = proof_fragment->read_idx;

                // mark hints
                back_file_reader_vbl_sl(proof_fragment);   // skip 00
                back_file_reader_vbl_sl(proof_fragment);
                delete_line.resize(2);  // first bytes should always be 00
                while (true) {
                    u64 hint = back_file_reader_vbl_sl(proof_fragment);
                    if (hint == 0)
                        break;
                    stats.marked_hints++;
                    auto insert_res = marked_clauses.insert({hint, MARK});
                    stats.marked_clauses_inserts++;
                    if (insert_res.second) {
                        // ID was last used here and can thus be deleted

                        // reencode hint
                        char encoding[10];
                        int len = encode_vbl(&encoding, hint);

                        // push hint to deletion line
                        for (int i = len - 1; i >= 0; i--)
                            delete_line.push_back(encoding[i]);
                    } else {
                        insert_res.first.value() = MARK;
                    }
                }
                if (marked_clauses.bucket_count() > stats.marked_clauses_max_buckets)
                    stats.marked_clauses_max_buckets = marked_clauses.bucket_count();

                // write delete line
                if (delete_line.size() > 2) {
                    delete_line.push_back('d');
                    write_delete_line();
                }

                // write add line
                proof_fragment->read_idx = hint_idx;
                write_line_backwards(line_idx);

                break;

            } default:
                snprintf(palrup_utils_msgstr, MSG_LEN, "Invalid directive '%c' while parsing proof.", back_file_reader_decode_char(proof_fragment, line_idx));
                palrup_utils_log_err(palrup_utils_msgstr);
                abort();
        }   // switch

        if (c == TRUSTED_CHK_CLS_PRODUCE)
            _last_processed_id = id;

        // finish line
        if (line_idx)
            back_file_reader_skip_to_idx(proof_fragment, line_idx - 1);
        else {
            back_file_reader_skip_to_idx(proof_fragment, 0);
            proof_fragment->buffer->size = 0;
        }
    }

    // keep contributing to communication
    while (!queue.terminate(on_message))
        stats.polls_after_finish++;
}

void ProofTrimmer::mark_empty_clause(std::string unsat_found_path) {
    // get solver id with empty clause
    int empty_clause_rank = INT32_MAX;
    for (const auto & entry : std::filesystem::directory_iterator(unsat_found_path))
        if (std::stoi(entry.path().filename()) < empty_clause_rank)
            empty_clause_rank = std::stoi(entry.path().filename());

    if (empty_clause_rank == INT32_MAX)
        palrup_utils_log_warn("No empty clause was found in local pass");

    if (empty_clause_rank == queue.rank())
        expect_empty_clause = true;
}

void ProofTrimmer::mark_next_import() {
    stats.marked_imports++;
    auto&& next = importQ.next();
    u64 id = next.first;
    int count = next.second;
    if (!id) {
        last_importQ_id = 0;
        return;
    }

    auto res = marked_clauses.insert({id, count});
    stats.marked_clauses_inserts++;
    if (!res.second)     // key already exists
        res.first.value() += count;
    else if (marked_clauses.bucket_count() > stats.marked_clauses_max_buckets)
        stats.marked_clauses_max_buckets = marked_clauses.bucket_count();
    
    last_importQ_id = id;
}

void ProofTrimmer::fetch_proxy(const u64 id) {
    // TODO: bin seach backup with const size buffer in multiset
    while (last_proxy_id >= id && (!back_file_reader_empty(trim_proxy))) {
        u64 tmp_id = back_file_reader_ul(trim_proxy);
        if (!tmp_id) continue;
        last_proxy_id = tmp_id;
        palrup_proxy.insert(last_proxy_id);
    }
}

void ProofTrimmer::parse_unused_hints() {
    stats.skipped_add_lines++;
    u64 hint_idx = proof_fragment->read_idx;
    back_file_reader_vbl_sl(proof_fragment);   // skip 00
    back_file_reader_vbl_sl(proof_fragment);
    while (true) {
        u64 hint = back_file_reader_vbl_sl(proof_fragment);
        if (hint == 0) break;
        if (hint % queue.size() == queue.rank())
            continue;   // not an imported clause
        used_imports.insert(hint);
        stats.used_imports_inserts++;
    }
    proof_fragment->read_idx = hint_idx;
}

void ProofTrimmer::write_line_backwards(u64 idx) {
    assert(idx <= proof_fragment->read_idx);

    // write as much data as possible into buffer
    u64 write_idx = std::max((long)idx, (long)(proof_fragment->read_idx - (write_buffer_cap - write_buffer.size())));
    assert(proof_fragment->read_idx >= write_idx);
    while (proof_fragment->read_idx > write_idx)
        write_buffer.push_back(proof_fragment->buffer->data[proof_fragment->read_idx--]);
    assert(write_buffer.size() <= write_buffer_cap);
    assert(write_buffer.capacity() <= write_buffer_cap);

    // flush buffer if necessary
    if (write_buffer.size() == write_buffer_cap) {
        stats.write_buffer_flushes++;
        palrup_utils_write_objs(write_buffer.data(), 1, write_buffer.size(), out_file);
        write_buffer.resize(0); // TODO: overwrites whole vector with 0 :(
    }

    // write rest of line into buffer
    while (proof_fragment->read_idx >= idx && proof_fragment->read_idx != (u64)-1 )
        write_buffer.push_back(proof_fragment->buffer->data[proof_fragment->read_idx--]);
    assert(write_buffer.size() <= write_buffer_cap);
    assert(write_buffer.capacity() <= write_buffer_cap);
}

void ProofTrimmer::write_delete_line() {
    stats.written_delete_lines++;
    // write as much data as possible
    u64 to_write = std::min((long)delete_line.size(), (long)(write_buffer_cap - write_buffer.size()));
    write_buffer.insert(write_buffer.end(), delete_line.begin(), delete_line.begin() + to_write);
    assert(write_buffer.size() <= write_buffer_cap);
    assert(write_buffer.capacity() <= write_buffer_cap);
    
    // flush buffer if necessary
    if (write_buffer.size() == write_buffer_cap) {
        palrup_utils_write_objs(write_buffer.data(), 1, write_buffer.size(), out_file);
        write_buffer.resize(0);
    }

    // write rest of deleline into buffer
    write_buffer.insert(write_buffer.end(), delete_line.begin() + to_write, delete_line.end());
    assert(write_buffer.size() <= write_buffer_cap);
    assert(write_buffer.capacity() <= write_buffer_cap);
}

void ProofTrimmer::reverse_outfile() {
    LabeledTimer rev_timer("Reverse_outfile");
    // (re)open file streams unbuffered
    fclose(out_file);
    out_file = fopen((fragment_path + ".trim~").c_str(), "rb+");
    assert(out_file);
    setvbuf(out_file, NULL, _IONBF, 0);
    fseek(out_file, 0, SEEK_END);
    FILE* out_file_rev = fopen((fragment_path + ".trim~").c_str(), "rb+");
    assert(out_file_rev);
    setvbuf(out_file_rev, NULL, _IONBF, 0);
    std::vector<u8> write_buffer_rev(write_buffer_cap);

    write_buffer.resize(write_buffer_cap);
    write_buffer_rev.resize(write_buffer_cap);
    assert(write_buffer.capacity() >= write_buffer_cap);
    assert(write_buffer.size() == write_buffer_cap);
    assert(write_buffer_rev.capacity() >= write_buffer_cap);
    assert(write_buffer_rev.size() == write_buffer_cap);

    u64 file_size = ftell(out_file);
    u64 reads = (file_size / 2) / write_buffer_cap;
    u8 tmp;
    for (size_t i = 0; i < reads; i++) {
        // read blocks
        palrup_utils_read_objs(write_buffer_rev.data(), 1, write_buffer_cap, out_file_rev);
        fseek(out_file_rev, -write_buffer_cap, SEEK_CUR);
        fseek(out_file, -write_buffer_cap, SEEK_CUR);
        palrup_utils_read_objs(write_buffer.data(), 1, write_buffer_cap, out_file);
        fseek(out_file, -write_buffer_cap, SEEK_CUR);

        // reverse blocks
        for (size_t i = 0; i < write_buffer_cap; i++) {
            tmp = write_buffer_rev[i];
            write_buffer_rev[i] = write_buffer[write_buffer_cap - 1 - i];
            write_buffer[write_buffer_cap - 1 - i] = tmp;
        }

        // write blocks
        palrup_utils_write_objs(write_buffer.data(), 1, write_buffer_cap, out_file);
        palrup_utils_write_objs(write_buffer_rev.data(), 1, write_buffer_cap, out_file_rev);
        fseek(out_file, -write_buffer_cap, SEEK_CUR);
    }
    
    // handle overlap
    long overlap_size = (long)(ftell(out_file) - ftell(out_file_rev));
    write_buffer.resize(overlap_size);
    write_buffer_rev.resize(overlap_size);
    palrup_utils_read_objs(write_buffer.data(), sizeof(u8), overlap_size, out_file_rev);
    fseek(out_file_rev, -overlap_size, SEEK_CUR);

    for (long i = 0; i < overlap_size; i++)
        write_buffer_rev[overlap_size - 1 - i] = write_buffer[i];
    palrup_utils_write_objs(write_buffer_rev.data(), sizeof(u8), overlap_size, out_file_rev);

    fclose(out_file_rev);
}


// TODO: everything about this is broken
// Overwriting entries with 0 corrupts the file order and thus successive calls
// to the binary search. We could just leave it in. This will result in 
// a never deleted entry in the hashtable down the line. A degraded
// hashset needs a file search for every entry down the line. But we 
// assume an external search to be extremely rare...
bool ProofTrimmer::external_bin_search(u64 id, struct back_file_reader* bfr) {
    // This might be a problem with the file reader buffer.
    // TODO: assert bfr to have capacity of 8n
    if (back_file_reader_empty(bfr))
        return false;

    if (bfr->buffer->size == 0)
        back_file_reader_fill(bfr);

    if (*((u64*)bfr->buffer->data) <= id) {
        // TODO: bin search?
        u64* data_ptr = (u64*)bfr->buffer->data;
        u64* end_ptr = (u64*)(bfr->buffer->data + bfr->read_idx);
        while (data_ptr < end_ptr)
            if (*data_ptr++ == id) {
                *(--data_ptr) = 0;
                return true;
            }
        return false;
    }

    // search in file
    FILE* proxy_file = bfr->file;
    if (ftell(proxy_file) == 0 )
        return false;
    long start = 0, orig_end = ftell(proxy_file), end = orig_end - sizeof(id);
    assert(end % sizeof(id) == 0);

    assert(end >= start);
    while (end >= start) {
        if (end - start <= 16 * sizeof(id)) {    // linear scan for basecase of <= 16 entries
            fseek(proxy_file, start, SEEK_SET);
            while (start <= end) {
                u64 tmp = palrup_utils_read_ul(proxy_file);
                if (tmp == id) {
                    // replace id with 0 and reset file
                    fseek(proxy_file, -sizeof(id), SEEK_CUR);
                    palrup_utils_write_ul(0, proxy_file);
                    fseek(proxy_file, orig_end, SEEK_SET);
                    return true;
                }
                start += sizeof(id);
            }

            // id not found
            fseek(proxy_file, orig_end, SEEK_SET);
            return false;
        } else {
            long mid = (start + end) / 2;
            mid = mid - (mid % sizeof(id));
            fseek(proxy_file, mid, SEEK_SET);
            u64 tmp = palrup_utils_read_ul(proxy_file);
            if (tmp == id) {
                fseek(proxy_file, -sizeof(id), SEEK_CUR);
                start = end = mid;
                // basecase will do the rest
            } else if (tmp > id) end = mid - sizeof(id);
            else start = mid + sizeof(id);
        }
    }

    assert(false);      // should never be reached
    fseek(proxy_file, 0, orig_end);
    return false;
}
