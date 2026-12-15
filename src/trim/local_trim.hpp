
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
    // TODO: merge marked_imports and repeatedly_marked_imports into one class
    /* Contains ids of imports that were used to derive clauses in the given fragment.
     * Imports that are not contained within this set can not be important, i.e., 
     * no message is necessary.
     */
    tsl::robin_set<u64> marked_imports;
    /* It is possible for a fragment to import the same clause n times.
     * Such imports will have one mark in marked_imports and n-1 marks in repeatedly_marked_imports.
     * We expect this to rarely happen and thus repeatedly_marked_imports to be mostly empty.
    */
    tsl::robin_map<u64, int> repeatedly_marked_imports;
    /* Bookkeeps which imports were used in unmarked addition lines.
     * This allows to map the marks in marked_imports to spezific import lines.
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

        operator std::string() {
            return "local_trim_stats: "
                      "read_lines:" + to_string(read_lines) + " "
                    + "messages_received:" + to_string(messages_received) + " "
                    + "messages_sent:" + to_string(messages_sent) + " "
                    + "skipped_imp_lines:" + to_string(skipped_imp_lines) + " "
                    + "kept_imp_lines:" + to_string(kept_imp_lines) + " "
                    + "skipped_add_lines:" + to_string(skipped_add_lines) + " "
                    + "kept_add_lines:" + to_string(kept_add_lines) + " "
                    + "skipped_delete_lines:" + to_string(skipped_delete_lines) + " "
                    + "written_delete_lines:" + to_string(written_delete_lines) + " "
                    + "marked_hints:" + to_string(marked_hints) + " "
                    + "marked_imports:" + to_string(marked_imports) + " "
                    + "repeatedly_imported_clauses:" + to_string(repeatedly_imported_clauses) + " "
                    + "write_buffer_flushes:" + to_string(write_buffer_flushes) + " "
                    + "polls_while_waiting:" + to_string(polls_while_waiting) + " "
                    + "polls_after_finish:" + to_string(polls_after_finish);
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
        void fetch_used_imports(u64 id);
        void parse_unused_hints();
        void write_line_backwards(u64 idx);
        void write_delete_line();
        void reverse_outfile();
        vector<string> calc_input_paths();
};
