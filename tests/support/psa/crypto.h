// Stand-in for the PSA types in helpers/compat/SHA256.h; the tests run no PSA crypto.
#pragma once
#include <stdint.h>
typedef struct { int unused; } psa_hash_operation_t;
typedef struct { int unused; } psa_mac_operation_t;
typedef uint32_t psa_key_id_t;
