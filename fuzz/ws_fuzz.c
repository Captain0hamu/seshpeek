#include "bsess_ws.h"

#include <stddef.h>
#include <stdint.h>

/* libFuzzer entry point: frame/assembler/limit/JSON decoder coverage.
 * Build with -DBSESS_FUZZING=ON and a Clang compiler. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size > BS_WS_LIMIT + 4096)
        return 0;
    bs_error error = {0};
    json_t *result = bs_ws_fuzz_decode(data, size, &error);
    json_decref(result);
    return 0;
}
