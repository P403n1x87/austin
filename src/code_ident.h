// This file is part of "austin" which is released under GPL.
//
// See file LICENCE or go to http://www.gnu.org/licenses/ for full license
// details.
//
// Austin is a Python frame stack sampler for CPython.
//
// Copyright (c) 2026 Gabriele N. Tornetta <phoenix1987@gmail.com>.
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

#include "mem.h"
#include "time_units.h"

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
