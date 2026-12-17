// This file is part of "austin" which is released under GPL.
//
// See file LICENCE or go to http://www.gnu.org/licenses/ for full license
// details.
//
// Austin is a Python frame stack sampler for CPython.
//
// Copyright (c) 2018-2025 Gabriele N. Tornetta <phoenix1987@gmail.com>.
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

// Helpers to inspect the type of a remote CPython object.

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hints.h"
#include "mem.h"
#include "version.h"

// Target pointer size: 4 for 32-bit Python (py_object_size == 8), 8 otherwise.
// Used for PyTypeObject field offsets which are all pointer-sized.
#define _TARGET_PTR_SIZE(py_v) ((py_v)->py_object_size <= 8 ? (ssize_t)4 : (ssize_t)8)

// tp_flags is at ob_type + PyObject_VAR_HEAD size + 18 ptr-sized fields.
// PyObject_VAR_HEAD = PyObject_HEAD (py_object_size) + ob_size (1 ptr-sized field).
#define _TP_FLAGS_OFF(py_v) (_TARGET_PTR_SIZE(py_v) * (1 + 18) + (py_v)->py_object_size)

// Set on int and str types and their subclasses (since CPython 3.0 and 3.1).
#define _PY_TPFLAGS_LONG_SUBCLASS    (1UL << 24)
#define _PY_TPFLAGS_UNICODE_SUBCLASS (1UL << 28)

// Read a target-process pointer (4 or 8 bytes depending on target architecture)
// from `addr`, zero-extended to raddr_t.  Handles cross-arch (64-bit Austin,
// 32-bit Python) correctly.
static inline raddr_t
_read_tgt_ptr(proc_ref_t pref, raddr_t addr, python_v* py_v) {
    ssize_t ps = _TARGET_PTR_SIZE(py_v);
    if (ps == (ssize_t)sizeof(raddr_t)) {
        raddr_t result = NULL;
        copy_memory(pref, addr, sizeof(raddr_t), &result);
        return result;
    }
    // 32-bit target pointer: read 4 bytes and zero-extend.
    // GCOV_EXCL_START
    uint32_t v = 0;
    if (success(copy_memory(pref, addr, 4, &v)))
        return (raddr_t)(uintptr_t)v;
    return NULL;
    // GCOV_EXCL_STOP
}

// A remote object: where it is, its type, and the type's flags.
typedef struct {
    raddr_t       origin; // remote address of the object
    raddr_t       type;   // remote address of its type (ob_type)
    unsigned long flags;  // the type's tp_flags
} py_object_t;

// Read the object at raddr: its ob_type, then the type's tp_flags.
static inline int
py_object_read(proc_ref_t pref, raddr_t raddr, python_v* py_v, py_object_t* out) {
    // ob_type is the last pointer in PyObject_HEAD.
    out->origin = raddr;
    out->type   = _read_tgt_ptr(pref, raddr + py_v->py_object_size - _TARGET_PTR_SIZE(py_v), py_v);
    out->flags  = 0;
    if (!isvalid(out->type)) // GCOV_EXCL_START
        FAIL;
    if (fail(copy_memory(pref, out->type + _TP_FLAGS_OFF(py_v), sizeof(out->flags), &out->flags)))
        FAIL;
    // GCOV_EXCL_STOP

    SUCCESS;
}

// Whether the object is a str (or subclass) instance.
static inline bool
py_object__is_str(const py_object_t* self) {
    return (self->flags & _PY_TPFLAGS_UNICODE_SUBCLASS) != 0;
}

// Whether the object is an int (or subclass) instance.
static inline bool
py_object__is_int(const py_object_t* self) {
    return (self->flags & _PY_TPFLAGS_LONG_SUBCLASS) != 0;
}
