
#include <mpi.h>
#include <bitset>

#include "local_trim.hpp"

extern "C" {
    #include "../options.h"
}

void run_trim(std::string palrup_path, std::string working_path) {
    ProofTrimmer(palrup_path, working_path, 1024, 1024).trim();
}

int main(int argc, char *argv[]) {
    MPI_Init(&argc, &argv);

    options_init();
    MPI_Comm_rank(MPI_COMM_WORLD, (int*)&(options.pal_id));

    // TODO: implement options

    // DEBUG Barrier
    // std::cout.setf(std::ios::unitbuf);
    // int rank;
    // MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    // std::cout << "[" << rank << "] PID: " << getpid() << std::endl;
    // MPI_Barrier(MPI_COMM_WORLD);
    // if (rank == 0) {
    //     std::cout << "Press Enter to continue.\n";
    //     std::ignore = std::getchar();
    // }
    // MPI_Barrier(MPI_COMM_WORLD);

    {
        ProofTrimmer trimmer = ProofTrimmer(argv[1], argv[2], 1024 * 1024 * 1024, 1024 * 1024);
        trimmer.trim();

        if (argc == 4) {
            // TODO: might be worth to allreduce the minimm id abd use this as the bitvector size.
            // Then we could skip the argument for num_clauses
            int orig_clauses = std::stoi(argv[3]);
            std::string unsat_core_string = "";
            vector<char> bit_vec = trimmer.get_unsat_core(orig_clauses);
            vector<char> receive_buff;

            if (options.pal_id == 0)
                receive_buff = vector<char>(bit_vec.size());

            MPI_Reduce(bit_vec.data(), receive_buff.data(), bit_vec.size(), MPI_CHAR, MPI_BOR, 0, MPI_COMM_WORLD);

            if (options.pal_id == 0) {
                std::string core = "";
                std::string non_core = "";
                int core_size = 0;
                int non_core_size = 0;
                for (size_t i = 0; i < receive_buff.size(); i++)
                    for (size_t j = 0; j < 8; j++) {
                        int id = i * 8 + j + 1;
                        if (id > 1280) continue;
                        if (receive_buff[i] & (1 << j)) {
                            core += " " + std::to_string(id);
                            core_size++;
                        } else {
                            non_core += " " + std::to_string(id);
                            non_core_size++;
                        }
                    }
                LOG("#Core: %i", core_size);
                LOG("#NON_Core: %i", non_core_size);
                assert(non_core_size + core_size == 1280);
                std::cout << "CORE:" << core << std::endl;
                std::cout << "NON_CORE:" << non_core << std::endl;
            }
        }
    }


    MPI_Finalize();
    return 0;
}

