#include "bsess_leveldb.h"

#include <stdint.h>
#include <stdlib.h>

/* libFuzzer entry points for LevelDB log/SSTable decoding and Snappy blocks.
 * Build with -DBSESS_FUZZING=ON and Clang. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    bs_error error = {0};
    unsigned char output[65536];
    size_t produced = 0;
    (void)bs_snappy_decompress(data, size, output, sizeof output, &produced, &error);
    error = (bs_error){0};
    if (size <= BS_LIMIT) {
        (void)bs_leveldb_parse_log(data, size, NULL, NULL, &error);
        error = (bs_error){0};
        (void)bs_leveldb_parse_sstable(data, size, NULL, NULL, &error);
    }
    return 0;
}
