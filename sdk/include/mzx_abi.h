/*
 * mzx_abi.h — MZX Library Module ABI, version 1.
 *
 * This header is the complete, dependency-free contract between the Mozhi
 * runtime and a compiled MZX library module (.mzx container holding a
 * platform shared library). Package developers implement modules in C,
 * C++, Rust, Go (cgo) or any language that can emit a shared library
 * exposing the three C symbols below.
 *
 * REQUIRED exported symbols (C linkage):
 *   const mz_module_desc* mz_module_init(void);
 *       Called exactly once per process when the module is first imported.
 *       Returns a static descriptor describing the module and its exports.
 *   void mz_value_free(mz_value* v);
 *       Frees a value tree that the module allocated (its own return
 *       values) using the module's own allocator. The runtime calls this
 *       after converting a returned value into Mozhi objects.
 *
 * OPTIONAL exported symbol:
 *   void mz_module_shutdown(void);
 *       Called once at process exit (after main() has finished) if present.
 *
 * Ownership contract (violation = crash, enforced only by discipline):
 *   - Arguments: the runtime owns the entire mz_value argument tree.
 *     The module must NOT free argument values and must NOT retain any
 *     pointer into them after its export function returns.
 *   - Return value: the module owns it. Build it with your own allocator
 *     (malloc, Rust alloc, ...), return it, and the runtime will deep-copy
 *     it into Mozhi objects and hand it back to your mz_value_free.
 *     After the runtime calls mz_value_free, the module must not access it.
 *   - Strings are UTF-8 byte arrays; the length excludes the NUL and the
 *     buffer must be NUL-terminated (Mozhi strings are C strings).
 *     Embedded NUL bytes are rejected by the runtime in returned strings.
 *
 * Error convention: an export returns a value of type MZ_VALUE_ERROR to
 * signal failure; the runtime propagates it as a Mozhi error object with
 * the given message (visible to the caller like any runtime error).
 *
 * Security note: a module executes native machine code with the full
 * privileges of the mozhi process. Only import containers from sources
 * you trust; the runtime verifies container checksums and ABI/platform
 * compatibility but cannot sandbox native code.
 *
 * See docs/MZX_MODULES.md for the container format and workflow.
 */
#ifndef MZX_ABI_H
#define MZX_ABI_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MZX_ABI_VERSION 1

/* Value types mirrored from the Mozhi interpreter (v1 surface). */
typedef enum {
    MZ_VALUE_NULL = 0,
    MZ_VALUE_INT,       /* as.i                                        */
    MZ_VALUE_FLOAT,     /* as.f                                        */
    MZ_VALUE_STRING,    /* as.s.ptr (NUL-terminated), as.s.len         */
    MZ_VALUE_BOOL,      /* as.b (0 or 1)                               */
    MZ_VALUE_ARRAY,     /* as.a.items[0..count)                        */
    MZ_VALUE_MAP,       /* as.m.keys/values[0..count), insertion order  */
    MZ_VALUE_ERROR      /* as.e.message                                */
} mz_type;

typedef struct mz_value mz_value;

struct mz_value {
    mz_type type;
    union {
        long long i;
        double f;
        int b;
        struct { const char* ptr; size_t len; } s;
        struct { mz_value** items; size_t count; } a;
        struct { const char** keys; mz_value** values; size_t count; } m;
        struct { const char* message; } e;
    } as;
};

/* One exported function. arity is the minimum required argument count;
 * pass -1 when any number of arguments is acceptable. The runtime passes
 * evaluated arguments as an mz_value array root (type MZ_VALUE_ARRAY). */
typedef struct {
    const char* name;
    int arity;
    mz_value* (*fn)(const mz_value* args, size_t argc);
} mz_export;

typedef struct {
    const char* name;      /* container identity: must equal the
                           * container metadata name (the [package]
                           * name, [A-Za-z0-9_-], <= 128 chars)       */
    const char* version;   /* module version string, <= 64 chars          */
    int abi;               /* must equal MZX_ABI_VERSION                  */
    size_t export_count;
    const mz_export* exports;
} mz_module_desc;

/* Required module-side symbols (implemented by the module, resolved by
 * the loader with dlsym). Declared here so the compiler enforces the
 * exact signatures in module sources. */
const mz_module_desc* mz_module_init(void);   /* required */
void mz_value_free(mz_value* v);              /* required */
void mz_module_shutdown(void);                /* optional */

/* Convenience constructors for C module authors (each returns a value
 * allocated with malloc; free the tree with mz_value_free). */
mz_value* mz_value_null_new(void);
mz_value* mz_value_int_new(long long v);
mz_value* mz_value_float_new(double v);
mz_value* mz_value_string_new(const char* s);      /* copies s          */
mz_value* mz_value_string_len_new(const char* s, size_t len);
mz_value* mz_value_bool_new(int v);
mz_value* mz_value_error_new(const char* message); /* copies message    */
mz_value* mz_value_array_new(size_t reserved);
int      mz_value_array_push(mz_value* arr, mz_value* item); /* takes ownership */
mz_value* mz_value_map_new(size_t reserved);
int      mz_value_map_set(mz_value* map, const char* key, mz_value* v); /* takes ownership */

#ifdef __cplusplus
}
#endif

#endif /* MZX_ABI_H */
