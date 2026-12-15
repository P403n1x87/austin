// This file is part of "austin" which is released under GPL.
//
// See file LICENCE or go to http://www.gnu.org/licenses/ for full license
// details.
//
// Austin is a Python frame stack sampler for CPython.
//
// Copyright (c) 2018-2021 Gabriele N. Tornetta <phoenix1987@gmail.com>.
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

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cache.h"
#include "frame.h"
#include "hints.h"
#include "platform.h"
#include "py_proc.h"
#include "py_string.h"
#include "python/misc.h"
#include "version.h"

typedef struct {
    size_t      size;
    frame_t**   base;
    ssize_t     pointer;
    py_frame_t* py_base;

    frame_t** native_base;
    ssize_t   native_pointer;

    char**  kernel_base;
    ssize_t kernel_pointer;
} stack_dt;

// Global stack pointer. This is a global variable that points to the allocated
// memory for stack unwinding.
#ifndef STACK_C
extern
#endif
    stack_dt* _stack;

// A second, independent stack instance for asyncio task coroutine-chain
// unwinding (see _py_asyncio__unwind_coro_chain in py_asyncio.c) -- kept
// separate from _stack so a task's chain can be unwound and resolved
// without clobbering whatever thread frames are already sitting in _stack,
// un-drained, while a per-thread task-list scan runs between a thread's own
// unwind and its stack_end. At most one task's chain is ever resident here
// at a time (each is fully unwound, resolved and emitted before the next),
// so it's sized much smaller than _stack -- see MAX_CORO_CHAIN_DEPTH in
// py_asyncio.c -- a coroutine chain never comes close to an OS thread's
// frame depth.
#ifndef STACK_C
extern
#endif
    stack_dt* _task_stack;

int
stack_allocate(size_t size);

void
stack_deallocate(void);

int
task_stack_allocate(size_t size);

void
task_stack_deallocate(void);

static inline bool
stack_has_cycle(void) {
    if (_stack->pointer < 2)
        return false;

    // This sucks! :( Worst case is quadratic in the stack height, but if the
    // sampled stacks are short on average, it might still be faster than the
    // overhead introduced by looking up from a set-like data structure.
    py_frame_t top = _stack->py_base[_stack->pointer - 1];
    for (ssize_t i = _stack->pointer - 2; i >= 0; i--) {
        if (top.origin == _stack->py_base[i].origin && top.origin != CFRAME_MAGIC)
            return true;
    }
    return false;
}

static inline void
stack_py_push(raddr_t origin, raddr_t code, int lasti) {
    _stack->py_base[_stack->pointer++] = (py_frame_t){.origin = origin, .code = code, .lasti = lasti};
}

#define stack_pointer() (_stack->pointer)
#define stack_push(frame)                        \
    { _stack->base[_stack->pointer++] = frame; }
#define stack_set(i, frame)      \
    { _stack->base[i] = frame; }
#define stack_pop()     (_stack->base[--_stack->pointer])
#define stack_py_pop()  (_stack->py_base[--_stack->pointer])
#define stack_py_get(i) (_stack->py_base[i])
#define stack_top()     (_stack->pointer ? _stack->base[_stack->pointer - 1] : NULL)
#define stack_reset()        \
    { _stack->pointer = 0; }
#define stack_is_valid() (_stack->base[_stack->pointer - 1]->line != 0)
#define stack_is_empty() (_stack->pointer == 0)
#define stack_full()     (_stack->pointer >= _stack->size)

// Task stack operations
static inline void
task_stack_py_push(raddr_t origin, raddr_t code, int lasti) {
    _task_stack->py_base[_task_stack->pointer++] = (py_frame_t){.origin = origin, .code = code, .lasti = lasti};
}

#define task_stack_pop() (_task_stack->base[--_task_stack->pointer])
#define task_stack_reset()        \
    { _task_stack->pointer = 0; }
#define task_stack_is_empty() (_task_stack->pointer == 0)
#define task_stack_full()     (_task_stack->pointer >= _task_stack->size)

// The number of frames in the task stack, not counting CFRAME_MAGIC markers.
static inline size_t
task_stack_frame_count(void) {
    size_t count = 0;
    for (ssize_t i = 0; i < _task_stack->pointer; i++)
        if (_task_stack->base[i] != CFRAME_MAGIC)
            count++;
    return count;
}

#define stack_py_push_cframe() (stack_py_push(CFRAME_MAGIC, NULL, 0))
#define stack_py_push_repeat() (stack_py_push(PYSTACK_REPEAT_MAGIC, NULL, 0))

#define stack_native_push(frame)                               \
    { _stack->native_base[_stack->native_pointer++] = frame; }
#define stack_native_pop()      (_stack->native_base[--_stack->native_pointer])
#define stack_native_top()      (_stack->native_pointer ? _stack->native_base[_stack->native_pointer - 1] : NULL)
#define stack_native_is_empty() (_stack->native_pointer == 0)
#define stack_native_full()     (_stack->native_pointer >= _stack->size)
#define stack_native_reset()        \
    { _stack->native_pointer = 0; }

#define stack_kernel_push(frame)                               \
    { _stack->kernel_base[_stack->kernel_pointer++] = frame; }
#define stack_kernel_pop()      (_stack->kernel_base[--_stack->kernel_pointer])
#define stack_kernel_is_empty() (_stack->kernel_pointer == 0)
#define stack_kernel_full()     (_stack->kernel_pointer >= _stack->size)
#define stack_kernel_reset()        \
    { _stack->kernel_pointer = 0; }

// Index of the Python frame whose raw origin address is `origin`, or -1
// (e.g. a repeat sample, which only has PYSTACK_REPEAT_MAGIC, never matches).
static inline ssize_t
stack_py_find_origin(raddr_t origin) {
    for (ssize_t i = 0; i < _stack->pointer; i++) {
        if (_stack->py_base[i].origin == origin)
            return i;
    }
    return -1;
}

// ----------------------------------------------------------------------------
// Cursor over the root-to-leaf interleave of _stack/_stack_native -- the
// same native/Python pairing mojo_event_handler__handle_stack_end (events.c)
// uses to drain a native-mode sample, exposed here so code that needs to
// locate a Python frame within that sequence (not just drain it) reuses the
// one pairing implementation instead of re-deriving EVAL_FRAME_MAGIC/
// CFRAME_MAGIC handling by hand -- see py_thread__split_task_stack_at.
typedef struct {
    ssize_t native_ptr;
    ssize_t py_ptr;
    bool    has_cframes;
} stack_interleave_t;

// Starts a walk over the current (full) _stack/_stack_native.
static inline stack_interleave_t
stack_interleave_begin(void) {
    ssize_t py_ptr      = _stack->pointer;
    bool    has_cframes = py_ptr > 0 && _stack->base[py_ptr - 1] == (frame_t*)CFRAME_MAGIC;
    if (has_cframes)
        py_ptr--;
    return (stack_interleave_t){.native_ptr = _stack->native_pointer, .py_ptr = py_ptr, .has_cframes = has_cframes};
}

// Pops the next unit from `it`: a plain native frame, or (for an
// EVAL_FRAME_MAGIC) the Python frame(s) it pairs with -- one, normally, or a
// whole has_cframes-terminated run when the root-most frame is a
// CSTACK-owned shim (any eval-loop reentry from C, not just 3.11/3.12 -- the
// common case). Calls visit(ctx, py_index, frame) per real frame, root-to-
// leaf (py_index is -1 for a plain native frame); a CFRAME_MAGIC terminator
// is consumed but not visited. Returns false once _stack_native is exhausted.
static inline bool
stack_interleave_next(stack_interleave_t* it, void (*visit)(void*, ssize_t, frame_t*), void* ctx) {
    if (it->native_ptr <= 0)
        return false;

    frame_t* native_frame = _stack->native_base[--it->native_ptr];
    if (!isvalid(native_frame)) // GCOV_EXCL_START
        return false;
    // GCOV_EXCL_STOP

    if (native_frame != (frame_t*)EVAL_FRAME_MAGIC) {
        visit(ctx, -1, native_frame);
        return true;
    }

    if (it->py_ptr <= 0)
        return true; // Python side exhausted -- this pairing is skipped, not the whole walk.

    it->py_ptr--;
    frame_t* frame = _stack->base[it->py_ptr];
    if (frame != (frame_t*)CFRAME_MAGIC)
        visit(ctx, it->py_ptr, frame);

    if (it->has_cframes) {
        while (frame != (frame_t*)CFRAME_MAGIC && it->py_ptr > 0) {
            it->py_ptr--;
            frame = _stack->base[it->py_ptr];
            if (frame != (frame_t*)CFRAME_MAGIC)
                visit(ctx, it->py_ptr, frame);
        }
    }

    return true;
}

// Drops indices [0, cut] from _stack's identity and resolved arrays alike,
// shifting the remainder down to index 0. memmove, not memcpy: the ranges
// commonly overlap (a short shift over a long remainder).
static inline void
stack_py_shift_left(ssize_t cut) {
    ssize_t remaining = _stack->pointer - cut - 1;
    if (remaining > 0) {
        memmove(_stack->py_base, _stack->py_base + cut + 1, (size_t)remaining * sizeof(*_stack->py_base));
        memmove(_stack->base, _stack->base + cut + 1, (size_t)remaining * sizeof(*_stack->base));
    }
    _stack->pointer = remaining;
}

// ----------------------------------------------------------------------------

// Support for datastack_chunk. This thread data was introduced in CPython 3.11
// and is used to store per-thread interpreter frame objects. Support for these
// chunks of memory allows us to copy all the frame objects in one go, thus
// reducing the number of syscalls needed to copy the individual frame objects.
// We expect that an added benefit of this is also a reduced error rate and
// higher overall accuracy.

// This is our representation of the linked list of stack chunks
typedef struct stack_chunk {
    raddr_t             origin;
    _PyStackChunk*      data;
    size_t              size; // bytes of data that can be used
    struct stack_chunk* previous;
    bool                scratch; // see _stack_chunk__scratch
} stack_chunk_t;

// Bounds against garbage read from a changing target (as CPython's own
// remote sampler does).
#define STACK_CHUNK_MAX_SIZE  (16 << 20)
#define STACK_CHUNK_MAX_DEPTH 256

static inline stack_chunk_t*
_stack_chunk_new(proc_ref_t pref, raddr_t origin, raddr_t top, mem_chunk_t* extra, int n_extra, int depth);

// ----------------------------------------------------------------------------
// A chunk, with its data, reused for the first copy of each sample, to save
// allocations. NULL if it is in use (or can't grow); release returns it.
static stack_chunk_t _scratch_chunk  = {.scratch = true};
static size_t        _scratch_cap    = 0;
static bool          _scratch_in_use = false;

static inline stack_chunk_t*
_stack_chunk__scratch(size_t size, bool release) {
    if (release || _scratch_in_use) {
        _scratch_in_use = _scratch_in_use && !release;
        return NULL;
    }
    if (size > _scratch_cap) {
        void* data = realloc(_scratch_chunk.data, size);
        if (!isvalid(data)) // GCOV_EXCL_LINE
            return NULL;    // GCOV_EXCL_LINE
        _scratch_chunk.data = (_PyStackChunk*)data;
        _scratch_cap        = size;
    }
    _scratch_chunk.previous = NULL;
    _scratch_in_use         = true;
    return &_scratch_chunk;
}

// Free the scratch chunk's data, e.g. on shutdown.
static inline void
stack_chunk__free_scratch(void) {
    sfree(_scratch_chunk.data);
    _scratch_cap    = 0;
    _scratch_in_use = false;
}

// ----------------------------------------------------------------------------
static inline stack_chunk_t*
_stack_chunk__copy(proc_ref_t pref, raddr_t origin, size_t size, mem_chunk_t* extra, int n_extra, int depth) {
    stack_chunk_t* chunk = depth == 0 ? _stack_chunk__scratch(size, false) : NULL;
    if (!isvalid(chunk) && isvalid(chunk = (stack_chunk_t*)calloc(1, sizeof(stack_chunk_t))))
        chunk->data = (_PyStackChunk*)malloc(size);
    if (!isvalid(chunk)) { // GCOV_EXCL_START
        set_error(MALLOC, "Cannot allocate memory for stack chunk");
        FAIL_PTR;
    } // GCOV_EXCL_STOP

    if (!isvalid(chunk->data)) { // GCOV_EXCL_START
        set_error(MALLOC, "Cannot allocate memory for stack chunk data");
        FAIL_GOTO(fail);
    } // GCOV_EXCL_STOP

    // Read the extra chunks with the same system call, if possible. Those
    // that couldn't be read get a zero length.
    mem_chunk_t chunks[MEM_CHUNKS_MAX] = {
        {origin, chunk->data, size}
    };
    for (int i = 0; i < n_extra && i < MEM_CHUNKS_MAX - 1; i++)
        chunks[i + 1] = extra[i];
    if (n_extra <= 0 || n_extra >= MEM_CHUNKS_MAX || fail(copy_memory_chunks(pref, chunks, n_extra + 1))) {
        for (int i = 0; i < n_extra; i++)
            extra[i].len = 0;
        if (copy_memory(pref, origin, size, chunk->data)) { // GCOV_EXCL_START
            FAIL_GOTO(fail);
        } // GCOV_EXCL_STOP
    }

    chunk->origin = origin;
    // A torn read can give the top of another chunk, so don't go past the end
    // of this one, as its copied header tells.
    chunk->size   = chunk->data->size < size ? chunk->data->size : size;

    if (chunk->data->previous != NULL) { // GCOV_EXCL_START
        if (depth >= STACK_CHUNK_MAX_DEPTH) {
            set_error(PYOBJECT, "Too many stack chunks");
            FAIL_GOTO(fail);
        }
        chunk->previous = _stack_chunk_new(pref, chunk->data->previous, NULL, NULL, 0, depth + 1);
        if (!isvalid(chunk->previous)) {
            FAIL_GOTO(fail);
        }
    } // GCOV_EXCL_STOP

    return chunk;

fail: // GCOV_EXCL_START
    if (chunk->scratch) {
        _stack_chunk__scratch(0, true);
        return NULL;
    }
    sfree(chunk->data);
    sfree(chunk);

    return NULL;
} // GCOV_EXCL_STOP

// ----------------------------------------------------------------------------
// Copy the stack chunk at origin. If top, the end of the part in use, is
// given, copy only that part, header included, with a single read, together
// with the extra chunks, if any.
static inline stack_chunk_t*
_stack_chunk_new(proc_ref_t pref, raddr_t origin, raddr_t top, mem_chunk_t* extra, int n_extra, int depth) {
    if (!isvalid(origin)) {
        set_error(NULL, "Invalid origin address for stack chunk");
        FAIL_PTR;
    }

    if (isvalid(top) && top > origin) {
        uintptr_t used = (uintptr_t)top - (uintptr_t)origin;
        if (used > offsetof(_PyStackChunk, data) && used <= STACK_CHUNK_MAX_SIZE)
            return _stack_chunk__copy(pref, origin, (size_t)used, extra, n_extra, depth);
    }

    _PyStackChunk original_chunk = {0};

    if (copy_datatype(pref, origin, original_chunk))
        FAIL_PTR;

    if (original_chunk.size <= offsetof(_PyStackChunk, data) || original_chunk.size > STACK_CHUNK_MAX_SIZE) {
        set_error(PYOBJECT, "Invalid stack chunk size");
        FAIL_PTR;
    }

    for (int i = 0; i < n_extra; i++)
        extra[i].len = 0;

    return _stack_chunk__copy(pref, origin, original_chunk.size, NULL, 0, depth);
}

#define stack_chunk_new(pref, origin, top, extra, n_extra) _stack_chunk_new(pref, origin, top, extra, n_extra, 0)

// ----------------------------------------------------------------------------
static inline void
stack_chunk__destroy(stack_chunk_t* chunk) {
    if (!isvalid(chunk))
        return;

    stack_chunk__destroy(chunk->previous);
    if (chunk->scratch) {
        _stack_chunk__scratch(0, true);
        return;
    }

    sfree(chunk->data);
    free(chunk);
}

// ----------------------------------------------------------------------------
// The local copy of the object of the given size at address, if all of it is
// in a copied chunk. Offsets are compared, as a garbage address can make
// address + size wrap around.
static inline void*
stack_chunk__resolve(stack_chunk_t* self, raddr_t address, size_t size) {
    uintptr_t offset = (uintptr_t)address - (uintptr_t)self->origin;
    if (address >= self->origin && size <= self->size && offset <= self->size - size)
        return (char*)self->data + offset;

    if (self->previous)                                             // GCOV_EXCL_LINE
        return stack_chunk__resolve(self->previous, address, size); // GCOV_EXCL_LINE

    return NULL;
}
