// This file is part of "austin" which is released under GPL.
//
// See file LICENCE or go to http://www.gnu.org/licenses/ for full license
// details.
//
// Austin is a Python frame stack sampler for CPython.
//
// Copyright (c) 2018-2022 Gabriele N. Tornetta <phoenix1987@gmail.com>.
// All rights reserved.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.

#pragma once

#include <string.h>

#include "cache.h"
#include "events.h"
#include "py_proc.h"
#include "py_string.h"
#include "timing.h"
#include "version.h"

// What is needed to tell whether the code object at a cached remote address is
// still the one that was cached, or a new one that has reused its memory.
typedef struct {
    uint64_t       hash;               // see _code__ident; 0 means "no identity"
    raddr_t        filename;           // remote address of co_filename
    raddr_t        scope;              // remote address of co_qualname (3.11+) or co_name
    bool           is_volatile;        // see _code__is_volatile
    bool           check_strings;      // compare the strings' contents too (3.10/3.11)
    microseconds_t strings_checked_at; // when the strings were last compared
} code_ident_t;

typedef unsigned char* line_table_t;

typedef struct {
    key_dt           key;
    cached_string_t* filename;
    cached_string_t* scope;
    line_table_t     line_table;
    size_t           line_table_size;
    unsigned int     first_line_number;
    raddr_t          co_tlbc_raddr; // cached _PyCodeArray* for TLBC (3.14+ FT); NULL otherwise
    raddr_t*         tlbc_entries;  // snapshot of _PyCodeArray.entries; NULL until first read
    ssize_t          tlbc_count;    // number of entries in the snapshot
    uint64_t         tlbc_gen;      // tlbc_generation at which the snapshot was taken
    code_ident_t     ident;
} code_t;

// ----------------------------------------------------------------------------
// Identity of a code object (local copy), used to detect cache entries whose
// remote address has been recycled by a new code object. co_version (3.12+)
// is unique per code object; older versions rely on the other fields.
static inline uint64_t
_code__ident(python_v* py_v, void* code) {
    uint64_t ident = 0xcbf29ce484222325ULL;
#define _CODE_IDENT_MIX(v)         \
    {                              \
        ident ^= (uint64_t)(v);    \
        ident *= 0x100000001b3ULL; \
    }
    _CODE_IDENT_MIX(V_FIELD_PTR(uintptr_t, code, py_code, o_filename));
    _CODE_IDENT_MIX(V_FIELD_PTR(uintptr_t, code, py_code, o_name));
    _CODE_IDENT_MIX(V_FIELD_PTR(uintptr_t, code, py_code, o_lnotab));
    _CODE_IDENT_MIX(V_FIELD_PTR(unsigned int, code, py_code, o_firstlineno));
    if (V_MIN(3, 11))
        _CODE_IDENT_MIX(V_FIELD_PTR(uintptr_t, code, py_code, o_qualname));
    if (V_EQ(3, 12) || V_EQ(3, 13)) {
        // Not in the debug offsets: co_version precedes co_localsplusnames
        // and co_localspluskinds, which precede co_filename.
        offset_t o_version = py_v->py_code.o_filename - 2 * sizeof(void*) - sizeof(uint32_t);
        _CODE_IDENT_MIX(*(uint32_t*)((char*)code + o_version));
    }
#undef _CODE_IDENT_MIX
    return ident ? ident : 1; // 0 means "no identity" GCOV_EXCL_BR_LINE
}

// 3.14+ invalidates the caches on code object generation changes instead.
#define code_cache_needs_validation() (!V_MIN(3, 14))

#define CO_OPTIMIZED 0x0001

// ----------------------------------------------------------------------------
// Whether a code object (local copy) is likely to be freed after it has run,
// i.e. module and class bodies and exec'd code, which lack CO_OPTIMIZED. Only
// these are validated on cache hits, as checking every frame is too costly.
static inline bool
_code__is_volatile(python_v* py_v, void* code) {
    return code_cache_needs_validation() && py_v->py_code.o_flags // GCOV_EXCL_BR_LINE
        && !(V_FIELD_PTR(int, code, py_code, o_flags) & CO_OPTIMIZED);
}

// ----------------------------------------------------------------------------
// Before 3.12 nothing in a code object tells it apart from a new one that has
// reused its memory, as the allocators tend to recycle its strings alongside
// it. So we also compare (the tail of) the contents of the strings at the
// cached addresses, which are inline in compact str objects.
#define code_cache_needs_strings() (!V_MIN(3, 12))

#define CODE_STRING_TAIL 256

// How often to compare the strings of a cached volatile code object, in
// microseconds. Recycled code objects whose strings were recycled alongside
// them are reported with their old names for at most this long, but checking
// them on every hit is costly.
#ifndef CODE_STRING_CHECK_PERIOD
#define CODE_STRING_CHECK_PERIOD 1000 // microseconds, i.e. 1ms
#endif

// Local copy of the header and (the tail of) the data of a compact str object.
typedef union {
    PyASCIIObject header;
    char          buf[sizeof(PyASCIIObject) + CODE_STRING_TAIL];
} code_string_t;

// ----------------------------------------------------------------------------
// Prepare reading the header of the str object at raddr, and the tail of its
// data, including the NUL terminator, if it is compact and holds value. That's
// a single chunk, unless the string is long.
static inline int
_code__string_chunks(mem_chunk_t* chunks, raddr_t raddr, const char* value, code_string_t* local) {
    size_t  len  = strlen(value);
    size_t  tail = len + 1 < CODE_STRING_TAIL ? len + 1 : CODE_STRING_TAIL;
    raddr_t data = p_ascii_data(raddr, sizeof(PyASCIIObject));

    if (tail == len + 1) {
        chunks[0] = (mem_chunk_t){raddr, local->buf, sizeof(PyASCIIObject) + tail};
        return 1;
    }

    chunks[0] = (mem_chunk_t){raddr, local->buf, sizeof(PyASCIIObject)};
    chunks[1] = (mem_chunk_t){data + len + 1 - tail, local->buf + sizeof(PyASCIIObject), tail};
    return 2;
}

// ----------------------------------------------------------------------------
// Whether the local copy of a str object might hold value. Only compact ASCII
// strings, i.e. most of those in code objects, have their data inline, so we
// can't tell for other ones.
static inline bool
_code__string_matches(const code_string_t* local, const char* value) {
    if (!(local->header.state.compact && local->header.state.ascii))
        return true;

    size_t len  = strlen(value);
    size_t tail = len + 1 < CODE_STRING_TAIL ? len + 1 : CODE_STRING_TAIL;

    return (size_t)local->header.length == len
        && memcmp(local->buf + sizeof(PyASCIIObject), value + len + 1 - tail, tail) == 0;
}

// ----------------------------------------------------------------------------
// Whether the code object at code_raddr is no longer the one with the given
// identity and strings, e.g. because it was freed and its memory reused. Only
// volatile code objects are checked, at the cost of a single read on Linux,
// and their strings only every CODE_STRING_CHECK_PERIOD.
static inline bool
_code__is_recycled(
    py_proc_t* py_proc, raddr_t code_raddr, code_ident_t* ident, const char* filename, const char* scope
) {
    if (!ident->is_volatile)
        return false;

    V_DESC(py_proc->py_v);

    V_ALLOCA(code, code);
    code_string_t filename_local;
    code_string_t scope_local;

    mem_chunk_t chunks[MEM_CHUNKS_MAX] = {
        {code_raddr, &code, py_v->py_code.size}
    };
    int n = 1;

    bool check_strings
        = ident->check_strings && _sample_timer_start - ident->strings_checked_at >= CODE_STRING_CHECK_PERIOD;

    if (check_strings) {
        n += _code__string_chunks(&chunks[n], ident->filename, filename, &filename_local);
        n += _code__string_chunks(&chunks[n], ident->scope, scope, &scope_local);
    }

    if (fail(copy_memory_chunks(py_proc->ref, chunks, n))) { // GCOV_EXCL_START
        // If the code object can be read, then its strings can too, unless
        // they are not the ones we cached.
        return check_strings;
    } // GCOV_EXCL_STOP

    if (_code__ident(py_v, code) != ident->hash)
        return true;

    if (!check_strings)
        return false;

    if (!(_code__string_matches(&filename_local, filename) && _code__string_matches(&scope_local, scope)))
        return true;

    ident->strings_checked_at = _sample_timer_start;

    return false;
}

// ----------------------------------------------------------------------------
static inline code_t*
code_new(
    key_dt key, cached_string_t* filename, cached_string_t* scope, line_table_t line_table, size_t line_table_size,
    unsigned int first_line_number, raddr_t co_tlbc_raddr
) {
    code_t* code = (code_t*)malloc(sizeof(code_t));
    if (!isvalid(code)) {
        return NULL;
    }

    code->key               = key;
    code->filename          = filename;
    code->scope             = scope;
    code->line_table        = line_table;
    code->line_table_size   = line_table_size;
    code->first_line_number = first_line_number;
    code->co_tlbc_raddr     = co_tlbc_raddr;
    code->tlbc_entries      = NULL;
    code->tlbc_count        = 0;
    code->tlbc_gen          = 0;
    code->ident             = (code_ident_t){0};

    return code;
}

// ----------------------------------------------------------------------------
static inline void
code__destroy(code_t* self) {
    if (!isvalid(self)) {
        return;
    }

    sfree(self->line_table);
    sfree(self->tlbc_entries);

    free(self);
}

// ----------------------------------------------------------------------------

#define _code__get_filename(self, pref, py_v)                                         \
    _string_remote(pref, *((raddr_t*)((void*)self + py_v->py_code.o_filename)), py_v)

#define _code__get_name(self, pref, py_v) _string_remote(pref, *((raddr_t*)((void*)self + py_v->py_code.o_name)), py_v)

#define _code__get_qualname(self, pref, py_v)                                         \
    _string_remote(pref, *((raddr_t*)((void*)self + py_v->py_code.o_qualname)), py_v)

#define _code__get_lnotab(self, pref, len, py_v)                                        \
    _bytes_remote(pref, *((raddr_t*)((void*)self + py_v->py_code.o_lnotab)), len, py_v)

// ----------------------------------------------------------------------------
// Get the cached string for key, taking ownership of its freshly read value.
// Strings are keyed by address, which can be recycled, so a cached value that
// differs is superseded by a new entry, which is emitted. The old one is kept,
// as cached frames might still point to it.
static inline cached_string_t*
_code__cached_string(py_proc_t* py_proc, key_dt key, char* value) {
    lru_cache_t*     cache  = py_proc->string_cache;
    cached_string_t* string = (cached_string_t*)lru_cache__maybe_hit(cache, key);

    if (isvalid(string) && strcmp(string->value, value) == 0) {
        free(value);
        return string;
    }

    string = cached_string_new(key, value);
    if (!isvalid(string)) { // GCOV_EXCL_START
        free(value);
        FAIL_PTR;
    } // GCOV_EXCL_STOP
    lru_cache__store(cache, key, string);

    event_handler__emit_new_string(string);

    return string;
}

// ----------------------------------------------------------------------------
static inline code_t*
_code_remote(py_proc_t* py_proc, raddr_t code_raddr) {
    V_DESC(py_proc->py_v);

    proc_ref_t pref = py_proc->ref;

    V_ALLOCA(code, code);

    if (fail(copy_py(pref, code_raddr, py_code, code)))
        FAIL_PTR;

    // Get the file name from the code object
    char* filename_value = _code__get_filename(&code, pref, py_v);
    if (!isvalid(filename_value)) {
        FAIL_PTR;
    }
    cached_string_t* filename = _code__cached_string(py_proc, py_string_key(code, o_filename), filename_value);
    if (!isvalid(filename)) { // GCOV_EXCL_START
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    // Get the function name from the code object
    char* scope_value = V_MIN(3, 11) ? _code__get_qualname(&code, pref, py_v) : _code__get_name(&code, pref, py_v);
    if (!isvalid(scope_value)) {
        FAIL_PTR;
    }
    cached_string_t* scope = _code__cached_string(
        py_proc, V_MIN(3, 11) ? py_string_key(code, o_qualname) : py_string_key(code, o_name), scope_value
    );
    if (!isvalid(scope)) { // GCOV_EXCL_START
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    // Get the code location table from the code object
    ssize_t      len    = 0;
    line_table_t lnotab = _code__get_lnotab(&code, pref, &len, py_v);
    if (!isvalid(lnotab)) {
        FAIL_PTR;
    }

    raddr_t co_tlbc_raddr = py_v->py_code.o_tlbc ? V_FIELD(raddr_t, code, py_code, o_tlbc) : NULL;

    code_t* result = code_new(
        (key_dt)code_raddr, filename, scope, lnotab, len, V_FIELD(unsigned int, code, py_code, o_firstlineno),
        co_tlbc_raddr
    );
    if (isvalid(result)) { // GCOV_EXCL_BR_LINE
        result->ident = (code_ident_t){
            .hash     = _code__ident(py_v, code),
            .filename = V_FIELD(raddr_t, code, py_code, o_filename),
            .scope
            = V_MIN(3, 11) ? V_FIELD(raddr_t, code, py_code, o_qualname) : V_FIELD(raddr_t, code, py_code, o_name),
            .is_volatile = _code__is_volatile(py_v, code),
        };
        result->ident.check_strings      = result->ident.is_volatile && code_cache_needs_strings();
        result->ident.strings_checked_at = _sample_timer_start;
    }

    return result;
}
