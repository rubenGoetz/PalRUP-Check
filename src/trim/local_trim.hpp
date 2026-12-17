
#include <fstream>

// Include the whole post office
#include <briefkasten/aggregators.hpp>
#include <briefkasten/buffered_queue.hpp>
#include <briefkasten/grid_indirection.hpp>
#include <briefkasten/indirection.hpp>
#include <briefkasten/queue_builder.hpp>

#include "../../lib/tsl/robin_map.h"
#include "../../lib/tsl/robin_set.h"
#include "backward_import_merger.hpp"
#include "two_layer_multi_set.hpp"

extern "C" {
    #include "backward_file_reader.h"
}

typedef unsigned long u64;
typedef unsigned char u8;

namespace bka = briefkasten;

class ProofTrimmer {
    std::string fragment_path;
    std::string working_path;
    struct back_file_reader* proof_fragment;
    struct back_file_reader* trim_proxy;
    bool expect_empty_clause = false;
    u64 write_buffer_cap;       // std::vector does not guaratee an exact capacity after reserve()
    std::vector<u8> write_buffer;
    std::vector<u8> delete_line;
    FILE* out_file;   // C style file IO to reuse existing code
    /* Contains key, value pairs with clause ids as keys.
     * Values encode the following information:
     *  v > 0  : there are still v expected messages concerning this id
     *  v == 0 : all expected messages were received and c(id) is redundant in global proof
     *  v < 0  : c(id) is needed by at least one pal and thus not redundat
     * Values get lazily decremented when messages arrive but are assured to encode
     * expected number of messages by the time the respective clause gets processed.
     */
    tsl::robin_map<u64, int> marked_clauses;
    /* Contains ids of imports that were used to derive clauses in the given fragment.
     * Imports that are not contained within this set can not be important, i.e., 
     * no message is necessary. TODO: Has max size of marked_imports_max_size and falls back to
     * external binary search if necessary.
     */
    TwoLayerMultiSet<u64> palrup_proxy;
    /* Bookkeeps which imports were used in unmarked addition lines.
     * This allows to map the marks in palrup_proxy to spezific import lines.
     * This is only needed if a clause has been imported multiple times.
    */
    tsl::robin_set<u64> used_imports;
    BackImpMerger importQ;
    u64 last_proxy_id = (u64)-1;
    u64 last_importQ_id = (u64)-1;
    u64 _last_processed_id = (u64)-1;

    // Encode false as negative. (Works, since proof generation is using singed ids)
    bka::Config conf;
    bka::BufferedMessageQueue<u64,
                              u64,
                              std::vector<u64>,
                              std::vector<u64>,
                              bka::aggregation::AppendMerger,
                              bka::aggregation::NoSplitter,
                              bka::aggregation::NoOpCleaner,
                              bka::PersistentReceiver> queue;

    // TODO: cont. gathering stats
    struct local_trim_stats {
        // Counters
        u64 read_lines                  = 0;
        u64 messages_received           = 0;
        u64 messages_sent               = 0;
        u64 skipped_imp_lines           = 0;
        u64 kept_imp_lines              = 0;
        u64 skipped_add_lines           = 0;
        u64 kept_add_lines              = 0;
        u64 skipped_delete_lines        = 0;
        u64 written_delete_lines        = 0;
        u64 marked_hints                = 0;
        u64 marked_imports              = 0;
        u64 repeatedly_imported_clauses = 0;
        u64 write_buffer_flushes        = 0;
        u64 polls_while_waiting         = 0;
        u64 polls_after_finish          = 0;
        u64 marked_clauses_inserts      = 0;
        u64 used_imports_inserts        = 0;

        // Meta statisics
        //u64 marked_clauses_max_size     = 0;
        u64 marked_clauses_max_buckets  = 0;

        operator std::string() {
            return "local_trim_stats:"
                      " read_lines:" + std::to_string(read_lines)
                    + " messages_received:" + std::to_string(messages_received)
                    + " messages_sent:" + std::to_string(messages_sent)
                    + " skipped_imp_lines:" + std::to_string(skipped_imp_lines)
                    + " kept_imp_lines:" + std::to_string(kept_imp_lines)
                    + " skipped_add_lines:" + std::to_string(skipped_add_lines)
                    + " kept_add_lines:" + std::to_string(kept_add_lines)
                    + " skipped_delete_lines:" + std::to_string(skipped_delete_lines)
                    + " written_delete_lines:" + std::to_string(written_delete_lines)
                    + " marked_hints:" + std::to_string(marked_hints)
                    + " marked_imports:" + std::to_string(marked_imports)
                    + " repeatedly_imported_clauses:" + std::to_string(repeatedly_imported_clauses)
                    + " write_buffer_flushes:" + std::to_string(write_buffer_flushes)
                    + " polls_while_waiting:" + std::to_string(polls_while_waiting)
                    + " polls_after_finish:" + std::to_string(polls_after_finish)
                    + " marked_clauses_inserts:" + std::to_string(marked_clauses_inserts)
                    + " used_imports_inserts:" + std::to_string(used_imports_inserts)
                    //+ " marked_clauses_max_size:" + std::to_string(marked_clauses_max_size)
                    + " marked_clauses_max_buckets:" + std::to_string(marked_clauses_max_buckets);
        }
    } stats;

    public:
        ProofTrimmer(std::string palrup_path,
                     std::string working_path,
                     u64 input_buffer_cap,
                     u64 write_buffer_size);
        ~ProofTrimmer();
        void trim();
        vector<char> get_unsat_core(int orig_clauses);

    private:
        void mark_empty_clause(std::string unsat_found_path);
        void mark_next_import();
        void fetch_proxy(u64 id);
        void parse_unused_hints();
        void write_line_backwards(u64 idx);
        void write_delete_line();
        void reverse_outfile();
        bool external_bin_search(u64 id, struct back_file_reader* bfr);
        vector<string> calc_input_paths();
};
