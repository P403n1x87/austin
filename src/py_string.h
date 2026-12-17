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

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cache.h"
#include "error.h"
#include "hints.h"
#include "logging.h"
#include "mem.h"
#include "platform.h"
#include "python/string.h"
#include "version.h"

#define MAGIC_TINY                7
#define MAGIC_BIG                 1000003
#define p_ascii_data(raddr, size) (raddr + size)

// ----------------------------------------------------------------------------
typedef struct _string {
    key_dt key;
    char*  value;
} cached_string_t;

static cached_string_t _unknown_scope __attribute__((unused)) = {.key = 1, .value = "<unknown>"};
#define UNKNOWN_SCOPE (&_unknown_scope)

static inline bool
is_pyeval_frame(cached_string_t* scope) {
    if (scope == UNKNOWN_SCOPE || !isvalid(scope->value))
        return false;
    // Traditional interpreter: _PyEval_EvalFrameDefault appears on the stack.
    // Tail-call interpreter (CPython 3.15+ with Clang): _PyEval_EvalFrameDefault
    // is tail-called away; opcode handlers (_TAIL_CALL_<OPCODE>) appear instead.
    // Anchor to the start of the name to avoid false positives.
    return isvalid(strstr(scope->value, "PyEval_EvalFrameDefault")) || strncmp(scope->value, "_TAIL_CALL_", 11) == 0;
}

static inline cached_string_t*
cached_string_new(key_dt key, char* value) {
    cached_string_t* cached_string = (cached_string_t*)malloc(sizeof(cached_string_t));
    if (!isvalid(cached_string)) { // GCOV_EXCL_START
        set_error(MALLOC, "Cannot allocate memory for cached string");
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    cached_string->key   = key;
    cached_string->value = value;

    return cached_string;
}

static inline void
cached_string_destroy(cached_string_t* cached_string) {
    if (isvalid(cached_string)) {
        sfree(cached_string->value);
        sfree(cached_string);
    }
}

// ----------------------------------------------------------------------------
static inline long
string__hash(char* string) {
    // Stolen from stringobject.c
    register unsigned char* p;
    register long           x;

    p = (unsigned char*)string;
    x = *p << MAGIC_TINY;
    while (*p != 0)
        x = (MAGIC_BIG * x) ^ *(p++);
    x ^= strlen(string);
    return x == 0 ? 1 : x;
}

// ----------------------------------------------------------------------------
// Encode a code point as UTF-8 into out, which must have room for 4 bytes, and
// return the number of bytes written. Surrogates and invalid code points, which
// UTF-8 can't represent, become U+FFFD.
static inline int
_utf8_encode_char(uint32_t c, char* out) {
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    // Python strings never hold code points above U+10FFFF, but don't trust the
    // remote data.
    if ((c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) // GCOV_EXCL_BR_LINE
        c = 0xFFFD;
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

// ----------------------------------------------------------------------------
// Convert the characters of a str object, stored with kind bytes each
// (latin-1, UCS-2 or UCS-4), to a newly allocated, NUL-terminated UTF-8
// string.
static inline char*
_utf8_from_ucs(const void* chars, ssize_t length, unsigned int kind) {
    // A latin-1 character takes at most 2 bytes in UTF-8, others at most 4.
    char* buffer = (char*)malloc(length * (kind == 1 ? 2 : 4) + 1);
    if (!isvalid(buffer)) { // GCOV_EXCL_START
        set_error(MALLOC, "Cannot allocate memory for string buffer");
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    char* out = buffer;
    for (ssize_t i = 0; i < length; i++) {
        uint32_t c  = kind == 1 ? ((const uint8_t*)chars)[i]
                    : kind == 2 ? ((const uint16_t*)chars)[i]
                                : ((const uint32_t*)chars)[i];
        out        += _utf8_encode_char(c, out);
    }
    *out = '\0';

    return buffer;
}

// ----------------------------------------------------------------------------
// Where the characters of a str object are, and how they are stored.
typedef struct {
    ssize_t      length; // number of characters
    unsigned int kind;   // bytes per character: 1, 2 or 4
    bool         ascii;  // the characters are ASCII, hence already UTF-8
    raddr_t      data;   // remote address of the characters
} py_str_layout_t;

// ----------------------------------------------------------------------------
// Read the layout of the str object at raddr. Compact strings keep their
// characters right after the object header, which is PyASCIIObject for ASCII
// strings and PyCompactUnicodeObject otherwise. Other (legacy) strings, e.g.
// instances of str subclasses, point to them with data.any.
static inline int
_string_layout(proc_ref_t pref, raddr_t raddr, python_v* py_v, py_str_layout_t* layout) {
    bool compact;

    // For Python 3.13+ (GIL and free-threaded) use the version-descriptor
    // unicode offsets to locate the state bitfield and the length. The
    // PyObject header is larger in free-threaded builds.
    if (V_MIN(3, 13) && py_v->py_unicode.ascii_size > 0) {
        // Read length[8] + hash[8] + state[8]. The state struct is 8 bytes on
        // all platforms (4-byte-aligned, padded to 8), but the bitfield layout
        // within it differs by compiler.
        char hdr[sizeof(ssize_t) + sizeof(Py_hash_t) + 2 * sizeof(uint32_t)];
        if (fail(copy_memory(pref, raddr + py_v->py_unicode.o_length, sizeof(hdr), hdr))) // GCOV_EXCL_LINE
            FAIL;                                                                         // GCOV_EXCL_LINE

        layout->length = *(ssize_t*)(hdr);

        if (py_v->py_unicode.ft_interned_byte) {
            // 3.14+ free-threaded: interned is a full unsigned char at byte +0
            // of the state struct. The compiler determines where
            // kind:3/compact:1/ascii:1 follow: GCC/Clang packs them at byte +1;
            // MSVC aligns unsigned int bitfields to a 4-byte boundary so they
            // land at byte +4. Probe on first use: try +1 (GCC), fall back to
            // +4 (MSVC).
            if (unlikely(py_v->py_unicode.ft_state_kind_byte < 0)) {
                // Probe: a valid kind is 1–4; if byte +1 gives that, it's GCC
                // layout.
                int kb1                             = *(uint8_t*)(hdr + sizeof(ssize_t) + sizeof(Py_hash_t) + 1) & 7;
                int kb4                             = *(uint8_t*)(hdr + sizeof(ssize_t) + sizeof(Py_hash_t) + 4) & 7;
                py_v->py_unicode.ft_state_kind_byte = (kb1 >= 1 && kb1 <= 4) ? 1 : (kb4 >= 1 && kb4 <= 4) ? 4 : 1;
                log_d("Probed FT unicode state kind byte at +%d", py_v->py_unicode.ft_state_kind_byte);
            }
            uint8_t bits = *(uint8_t*)(hdr + sizeof(ssize_t) + sizeof(Py_hash_t) + py_v->py_unicode.ft_state_kind_byte);
            layout->kind = bits & 7;
            compact      = (bits >> 3) & 1;
            layout->ascii = (bits >> 4) & 1;
        } else {
            // GIL builds and 3.13 free-threaded: classic 2-bit interned bitfield.
            uint32_t state_word = *(uint32_t*)(hdr + sizeof(ssize_t) + sizeof(Py_hash_t));

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
            layout->kind  = (state_word >> 27) & 7;
            compact       = (state_word >> 26) & 1;
            layout->ascii = (state_word >> 25) & 1;
#else
            layout->kind  = (state_word >> 2) & 7;
            compact       = (state_word >> 5) & 1;
            layout->ascii = (state_word >> 6) & 1;
#endif
        }

        // PyCompactUnicodeObject adds utf8_length and utf8 to PyASCIIObject.
        raddr_t after_compact = raddr + py_v->py_unicode.ascii_size + sizeof(ssize_t) + sizeof(raddr_t);
        if (compact) { // GCOV_EXCL_BR_LINE
            layout->data = layout->ascii ? p_ascii_data(raddr, py_v->py_unicode.ascii_size) : after_compact;
        } else { // GCOV_EXCL_START
            // Legacy strings, e.g. instances of str subclasses, which the
            // objects we read are not expected to be.
            if (fail(copy_memory(pref, after_compact, sizeof(raddr_t), &layout->data)))
                FAIL;
        } // GCOV_EXCL_STOP
    } else {
        // Legacy path for Python < 3.13: use hardcoded GIL struct layout.
        PyUnicodeObject unicode;
        if (fail(copy_datatype(pref, raddr, unicode)))
            FAIL;

        PyASCIIObject ascii = unicode.v3._base._base;

        layout->length = ascii.length;
        layout->kind   = ascii.state.kind;
        layout->ascii  = ascii.state.ascii;
        compact        = ascii.state.compact;

        if (compact) { // GCOV_EXCL_BR_LINE
            if (V_MIN(3, 12))
                layout->data = layout->ascii ? p_ascii_data(raddr, sizeof(unicode.v3_12._base._base))
                                             : p_ascii_data(raddr, sizeof(unicode.v3_12._base));
            else
                layout->data = layout->ascii ? p_ascii_data(raddr, sizeof(unicode.v3._base._base))
                                             : p_ascii_data(raddr, sizeof(unicode.v3._base));
        } else { // GCOV_EXCL_START
            // Legacy strings, e.g. instances of str subclasses, which the
            // objects we read are not expected to be.
            layout->data = V_MIN(3, 12) ? unicode.v3_12.data.any : unicode.v3.data.any;
        } // GCOV_EXCL_STOP
    }

    if (layout->kind != 1 && layout->kind != 2 && layout->kind != 4) { // GCOV_EXCL_START
        set_error(PYOBJECT, "Invalid PyASCIIObject kind");
        FAIL;
    } // GCOV_EXCL_STOP

    if (!isvalid(layout->data)) { // GCOV_EXCL_START
        set_error(PYOBJECT, "Invalid PyASCIIObject data pointer");
        FAIL;
    } // GCOV_EXCL_STOP

    if (layout->length < 0 || layout->length > 4096) { // GCOV_EXCL_START
        set_error(PYOBJECT, "Invalid string length");
        FAIL;
    } // GCOV_EXCL_STOP

    SUCCESS;
}

// ----------------------------------------------------------------------------
// Reject characters a real str can't have (see _PyUnicode_CheckConsistency):
// ASCII is kind 1 and below 0x80, others use the smallest kind that fits.
static inline int
_string_check_chars(const void* chars, ssize_t length, unsigned int kind, bool ascii) {
    uint32_t top = 0; // OR, or maximum, of the characters

    switch (kind) {
    case 1:
        for (ssize_t i = 0; i < length; i++)
            top |= ((const uint8_t*)chars)[i];
        if (ascii ? top >= 0x80 : top < 0x80)
            goto invalid;
        break;
    case 2:
        for (ssize_t i = 0; i < length; i++)
            top |= ((const uint16_t*)chars)[i];
        if (ascii || top < 0x100)
            goto invalid;
        break;
    case 4:
        // The upper bound needs the actual maximum.
        for (ssize_t i = 0; i < length; i++) {
            uint32_t c = ((const uint32_t*)chars)[i];
            top        = c > top ? c : top;
        }
        if (ascii || top < 0x10000 || top > 0x10FFFF)
            goto invalid;
        break;
    default: // GCOV_EXCL_START
        goto invalid;
    } // GCOV_EXCL_STOP

    SUCCESS;

invalid:
    set_error(PYOBJECT, "Invalid str characters");
    FAIL;
}

// ----------------------------------------------------------------------------
// Read the str object at raddr as a newly allocated, NUL-terminated UTF-8
// string.
static inline char*
_string_remote(proc_ref_t pref, raddr_t raddr, python_v* py_v) {
    py_str_layout_t layout;
    if (fail(_string_layout(pref, raddr, py_v, &layout)))
        FAIL_PTR;

    ssize_t size  = layout.length * layout.kind;
    char*   chars = (char*)malloc(size + 1);
    if (!isvalid(chars)) { // GCOV_EXCL_START
        set_error(MALLOC, "Cannot allocate memory for string buffer");
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    if (fail(copy_memory(pref, layout.data, size, chars))) { // GCOV_EXCL_START
        free(chars);
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    if (fail(_string_check_chars(chars, layout.length, layout.kind, layout.ascii))) {
        free(chars);
        FAIL_PTR;
    }

    // ASCII characters are already UTF-8.
    if (layout.ascii) {
        chars[size] = '\0';
        return chars;
    }

    char* buffer = _utf8_from_ucs(chars, layout.length, layout.kind);
    free(chars);
    return buffer;
}

// ----------------------------------------------------------------------------
static inline unsigned char*
_bytes_remote(proc_ref_t pref, raddr_t raddr, ssize_t* size, python_v* py_v) {
    ssize_t        len   = 0;
    unsigned char* array = NULL;

    // ob_size is at offset py_object_size (right after the PyObject header).
    if (fail(copy_memory(pref, raddr + py_v->py_object_size, sizeof(ssize_t), &len))) // GCOV_EXCL_LINE
        FAIL_PTR;                                                                     // GCOV_EXCL_LINE
    len++;                                                                            // Include null-terminator

    if (len < 1) { // GCOV_EXCL_START
        set_error(PYOBJECT, "PyBytesObject is too short");
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    if (len > (100 << 20)) { // GCOV_EXCL_START
        set_error(PYOBJECT, "PyBytesObject size too big to be valid");
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    array = (unsigned char*)malloc((len + 1) * sizeof(unsigned char*));
    if (!isvalid(array)) { // GCOV_EXCL_START
        set_error(MALLOC, "Cannot allocate memory for PyBytesObject buffer");
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    // ob_sval is at py_object_size + ob_size[8] + ob_shash[8] = py_object_size + 16
    if (fail(copy_memory(pref, raddr + py_v->py_object_size + 16, len, array))) { // GCOV_EXCL_START
        free(array);
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    array[len] = 0;
    *size      = len - 1;

    return array;
}

#define py_string_key(code, field) ptr_key(*((raddr_t*)((raddr_t) & code + py_v->py_code.field)))
