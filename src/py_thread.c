// This file is part of "austin" which is released under GPL.
//
// See file LICENCE or go to http://www.gnu.org/licenses/ for full license
// details.
//
// Austin is a Python frame stack sampler for CPython.
//
// Copyright (c) 2018 Gabriele N. Tornetta <phoenix1987@gmail.com>.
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

#define PY_THREAD_C

#include <inttypes.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "argparse.h"
#include "cache.h"
#include "error.h"
#include "events.h"
#include "hints.h"
#include "logging.h"
#include "mem.h"
#include "platform.h"
#include "stack.h"
#include "version.h"

#include "py_thread.h"
#include "py_thread_name.h"

// ---- PRIVATE ---------------------------------------------------------------

static size_t max_pid = 0;

// Buffer for formatting native frame filenames. Only needed on platforms /
// architectures that actually perform native unwinding. Declared here so it
// is visible to the platform headers included below.
#if !defined(PL_LINUX) || defined(AUSTINP) || defined(__x86_64__) || defined(__aarch64__)
static char _native_buf[MAXLEN];
#endif

// ----------------------------------------------------------------------------
// -- Platform-dependent implementations.
// ----------------------------------------------------------------------------

#if defined(PL_LINUX)

#include "linux/addr2line.h"
#include "linux/py_thread.h"

#elif defined(PL_WIN)

#include "win/addr2line.h"
#include "win/py_thread.h"

#elif defined(PL_MACOS)

#include "mac/addr2line.h"
#include "mac/common.h"
#include "mac/py_thread.h"

#endif

// ----------------------------------------------------------------------------

// ----------------------------------------------------------------------------
static inline int
_py_thread__resolve_py_stack(py_thread_t* self, stack_dt* stack) {
    lru_cache_t* cache = self->proc->frame_cache;

    for (int i = 0; i < stack->pointer; i++) {
        py_frame_t py_frame = stack->py_base[i];

        // TODO: we can avoid this branching by checking the top of the stack
        // beforehand.
        if (py_frame.origin == PYSTACK_REPEAT_MAGIC) {
            stack->base[i] = (frame_t*)PYSTACK_REPEAT_MAGIC;
            break;
        }

        if (py_frame.origin == CFRAME_MAGIC) {
            stack->base[i] = (frame_t*)CFRAME_MAGIC;
            continue;
        }

        int      lasti     = py_frame.lasti;
        key_dt   frame_key = py_frame_key(py_frame.code, lasti);
        frame_t* frame     = lru_cache__maybe_hit(cache, frame_key);

        // A volatile code object might have been freed and its address reused.
        if (isvalid(frame)
            && _code__is_recycled(
                self->proc, py_frame.code, &frame->code_ident, frame->filename->value, frame->scope->value
            ))
            frame = NULL;

        if (!isvalid(frame)) {
            frame = _frame_remote(self->proc, py_frame.code, lasti);
            if (!isvalid(frame)) {
                // Truncate the stack to the point where we have successfully resolved.
                stack->pointer = i;
                FAIL;
            }
            // Not lru_cache__replace: a stale frame might still be on this
            // stack (e.g. on a key collision), so let the LRU dispose of it.
            lru_cache__store(cache, frame_key, frame);

            event_handler__emit_new_frame(frame);
        }

        stack->base[i] = frame;
    }

    SUCCESS;
}

// ----------------------------------------------------------------------------
static inline int
_py_thread__resolve_thread_py_stack(py_thread_t* self) {
    return _py_thread__resolve_py_stack(self, _stack);
}

// ----------------------------------------------------------------------------
static inline int
_py_thread__resolve_task_py_stack(py_thread_t* self) {
    return _py_thread__resolve_py_stack(self, _task_stack);
}

// Frames outside of the stack chunk (e.g. entry frames on the C stack, and
// coroutine frames), read along with it at the addresses they last had.
static char        _outside[4][256];
static mem_chunk_t _outside_read[4];
static int         _n_outside = 0;

// ----------------------------------------------------------------------------
static inline uint64_t
_stack_id_mix(uint64_t hash, uintptr_t value) {
    hash = (hash ^ (uint64_t)value) * 0x100000001b3ULL;
    return hash ^ (hash >> 32);
}

// ----------------------------------------------------------------------------
// The identity of the stack: a hash of the address, code object and
// instruction of every frame, as a frame at the same address and instruction
// can be a new call with different callers. Frames are read from the copy of
// the stack chunk if they are in it. Returns 0 if the stack can't be read.
static inline uint64_t
_py_thread__stack_id(py_thread_t* self, thread_tracker_entry_t* entry) {
    V_DESC(self->proc->py_v);

    py_proc_t* proc       = self->proc;
    void*      outside[4] = {NULL};
    int        n_outside  = 0;
    raddr_t    curr       = self->top_frame;
    uint64_t   hash       = 0xcbf29ce484222325ULL;

    V_ALLOCA(iframe, fi);

    // A freed code object can be replaced by a new one at the same address.
    // 3.14+ counts them, so we can tell when it might have happened.
    if (isvalid(proc->current_interp_state))
        hash = _stack_id_mix(hash, proc->current_interp_state->code_object_gen);

    if (V_MIN(3, 11) && !V_MIN(3, 13) && isvalid(curr)) {
        // 3.11-3.12: top_frame is a CFrame pointer.
        PyCFrame cframe;
        if (fail(copy_py(proc->ref, curr, py_cframe, cframe)))
            return 0;
        curr = V_FIELD(raddr_t, cframe, py_cframe, o_current_frame);
    }

    for (int depth = 0; isvalid(curr); depth++) {
        raddr_t code, instr, next;
        if (depth >= MAX_STACK_SIZE)
            return 0;

        if (V_MIN(3, 11)) {
            void* frame = isvalid(self->stack) ? stack_chunk__resolve(self->stack, curr, py_v->py_iframe.size) : NULL;
            if (!isvalid(frame)) {
                if (n_outside < 4)
                    outside[n_outside++] = curr;
                for (int i = 0; !isvalid(frame) && i < _n_outside; i++)
                    if (_outside_read[i].len && _outside_read[i].addr == curr)
                        frame = _outside[i];
            }
            if (!isvalid(frame)) {
                if (fail(copy_py(proc->ref, curr, py_iframe, fi)))
                    return 0;
                frame = &fi;
            }
            code  = V_FIELD_PTR(raddr_t, frame, py_iframe, o_code);
            instr = V_FIELD_PTR(raddr_t, frame, py_iframe, o_prev_instr);
            next  = V_FIELD_PTR(raddr_t, frame, py_iframe, o_previous);
            // Strip the _PyStackRef tag bits (see _py_thread__push_local_iframe).
            if (proc->free_threaded)
                code = (raddr_t)((uintptr_t)code & ~(uintptr_t)3);
            else if (V_MIN(3, 15))
                code = (raddr_t)((uintptr_t)code & ~(uintptr_t)1);
        } else {
            PyFrameObject fr;
            if (fail(copy_py(proc->ref, curr, py_frame, fr)))
                return 0;
            code  = V_FIELD(raddr_t, fr, py_frame, o_code);
            instr = (raddr_t)(uintptr_t)(unsigned int)V_FIELD(int, fr, py_frame, o_lasti);
            next  = V_FIELD(raddr_t, fr, py_frame, o_back);
        }

        if (next == curr)
            return 0;

        hash = _stack_id_mix(hash, (uintptr_t)curr);
        hash = _stack_id_mix(hash, (uintptr_t)code);
        hash = _stack_id_mix(hash, (uintptr_t)instr);
        curr = next;
    }

    memcpy(entry->outside, outside, sizeof(outside));

    return hash ? hash : 1;
}

// ----------------------------------------------------------------------------
static inline int
_py_thread__push_remote_frame(py_thread_t* self, raddr_t* prev) {
    PyFrameObject frame;

    if (fail(copy_remote_v(self->proc->ref, *prev, frame, self->proc->py_v->py_frame.size)))
        FAIL;

    V_DESC(self->proc->py_v);

    raddr_t origin = *prev;

    *prev = V_FIELD(raddr_t, frame, py_frame, o_back);
    if (unlikely(origin == *prev)) { // GCOV_EXCL_START
        set_error(PYOBJECT, "Frame points to itself");
        FAIL;
    } // GCOV_EXCL_STOP

    stack_py_push(origin, V_FIELD(raddr_t, frame, py_frame, o_code), V_FIELD(int, frame, py_frame, o_lasti));

    SUCCESS;
}

// ----------------------------------------------------------------------------
#define REL(raddr, block, base) (raddr - block.lo + base)

#ifdef DEBUG
static unsigned int _stack_chunk_count  = 0;
static unsigned int _stack_chunk_misses = 0;
#endif

// ----------------------------------------------------------------------------
static inline int
_py_thread__push_local_iframe(py_thread_t* self, void* iframe, raddr_t* prev) {
    V_DESC(self->proc->py_v);

    raddr_t origin     = *prev;
    raddr_t code_raddr = V_FIELD_PTR(raddr_t, iframe, py_iframe, o_code);
    // f_executable is a _PyStackRef tagged pointer. Strip the tag bits to get
    // the actual PyObject* address:
    //   - Free-threaded builds: Py_TAG_BITS = 0x3 (bits 0-1)
    //   - 3.15+ GIL builds: Py_TAG_REFCNT = 0x1 (bit 0); new in 3.15 — prior
    //     GIL builds stored a raw pointer with no tag.
    if (self->proc->free_threaded)
        code_raddr = (raddr_t)((uintptr_t)code_raddr & ~(uintptr_t)3);
    else if (V_MIN(3, 15))
        code_raddr = (raddr_t)((uintptr_t)code_raddr & ~(uintptr_t)1);

    *prev = V_FIELD_PTR(raddr_t, iframe, py_iframe, o_previous);
    if (unlikely(origin == *prev)) {
        set_error(PYOBJECT, "Interpreter frame points to itself");
        FAIL;
    }

    if (V_MIN(3, 12) && V_FIELD_PTR(char, iframe, py_iframe, o_owner) >= FRAME_OWNED_BY_SHIM) {
        // In 3.15+, contextvars.Context.run() creates a nested _PyEval_EvalFrameDefault
        // call, producing intermediate entry frames whose `previous` links back to the
        // outer eval loop's Python frame (e.g. Thread._bootstrap_inner). Skip these
        // intermediate entry frames and continue the walk outward. Only the base entry
        // frame (tstate->base_frame, previous == NULL) terminates the walk.
        if (V_MIN(3, 15) && isvalid(*prev))
            SUCCESS;

        // This is a shim/entry frame that marks the beginning of a Python eval loop.
        if (pargs_native)
            stack_py_push_cframe();
        SUCCESS;
    }

    raddr_t instr_ptr = V_FIELD_PTR(raddr_t, iframe, py_iframe, o_prev_instr);
    int     lasti     = 0;

    // In free-threaded Python 3.14+, instr_ptr points into a thread-local bytecode
    // copy (TLBC).  Compute lasti relative to the correct TLBC entry base, not
    // co_code_adaptive, so that line-number resolution is accurate for all threads.
    if (py_v->py_iframe.o_tlbc_index && py_v->py_code.o_tlbc) {
        int32_t tlbc_idx = V_FIELD_PTR(int32_t, iframe, py_iframe, o_tlbc_index);
        if (tlbc_idx > 0) {
            code_t* cached_code   = lru_cache__maybe_hit(self->proc->code_cache, (key_dt)code_raddr);
            raddr_t co_tlbc_raddr = cached_code ? cached_code->co_tlbc_raddr : NULL;

            if (!isvalid(co_tlbc_raddr)) { // GCOV_EXCL_BR_LINE
                copy_memory(self->proc->ref, code_raddr + py_v->py_code.o_tlbc, sizeof(co_tlbc_raddr), &co_tlbc_raddr);
            }

            if (isvalid(co_tlbc_raddr)) { // GCOV_EXCL_BR_LINE
                raddr_t tlbc_base = NULL;

                // Use the cached _PyCodeArray snapshot when the generation
                // matches and the index is in range
                uint64_t cur_tlbc_gen = self->proc->tlbc_generation;
                if (cached_code && cached_code->tlbc_gen == cur_tlbc_gen && tlbc_idx < cached_code->tlbc_count) {
                    tlbc_base = cached_code->tlbc_entries[tlbc_idx];
                } else {
                    // Read the full array header to get count, then all entries.
                    ssize_t count = 0;
                    if (success(copy_memory(self->proc->ref, co_tlbc_raddr, sizeof(count), &count))
                        && count > 0) { // GCOV_EXCL_BR_LINE
                        raddr_t* entries = (raddr_t*)malloc((size_t)count * sizeof(raddr_t));
                        if (isvalid(entries)
                            && success(copy_memory(
                                self->proc->ref, co_tlbc_raddr + sizeof(ssize_t), (size_t)count * sizeof(raddr_t),
                                entries
                            ))) {
                            if (tlbc_idx < count)
                                tlbc_base = entries[tlbc_idx]; // cppcheck-suppress uninitdata
                            if (cached_code) {
                                sfree(cached_code->tlbc_entries);
                                cached_code->tlbc_entries = entries;
                                cached_code->tlbc_count   = count;
                                cached_code->tlbc_gen     = cur_tlbc_gen;
                            } else {
                                free(entries);
                            }
                        } else {
                            sfree(entries);
                        }
                    }
                    // Fall back to single-entry read if array fetch failed.
                    if (!isvalid(tlbc_base)) {
                        copy_memory(
                            self->proc->ref,
                            co_tlbc_raddr + sizeof(ssize_t) + (ssize_t)tlbc_idx * (ssize_t)sizeof(raddr_t),
                            sizeof(tlbc_base), &tlbc_base
                        );
                    }
                }

                if (isvalid(tlbc_base)) { // GCOV_EXCL_BR_LINE
                    lasti = (int)(instr_ptr - tlbc_base) / (int)sizeof(_Py_CODEUNIT);
                    goto push_frame;
                }
            }
        }
    }

    lasti = V_LASTI(instr_ptr, code_raddr);

push_frame:
    stack_py_push(origin, code_raddr, lasti);

    if (pargs_native && V_EQ(3, 11) && V_FIELD_PTR(int, iframe, py_iframe, o_is_entry)) {
        // This marks the end of a CFrame
        stack_py_push_cframe();
    }

    SUCCESS;
}

// ----------------------------------------------------------------------------
static inline int
_py_thread__push_remote_iframe(py_thread_t* self, raddr_t* prev) {
    V_DESC(self->proc->py_v);

    V_ALLOCA(iframe, iframe);

    if (fail(copy_py(self->proc->ref, *prev, py_iframe, iframe)))
        FAIL;

    return _py_thread__push_local_iframe(self, &iframe, prev);
}

// ----------------------------------------------------------------------------
static inline int
_py_thread__push_iframe(py_thread_t* self, raddr_t* prev) {
    raddr_t raddr = *prev;
    if (isvalid(self->stack)) {
#ifdef DEBUG
        _stack_chunk_count++;
#endif

        void* resolved_addr
            = isvalid(self->stack) ? stack_chunk__resolve(self->stack, raddr, self->proc->py_v->py_iframe.size) : NULL;
        if (isvalid(resolved_addr)) {
            return _py_thread__push_local_iframe(self, resolved_addr, prev);
        }

#ifdef DEBUG
        _stack_chunk_misses++;
#endif
    }

    return _py_thread__push_remote_iframe(self, prev);
} /* _py_thread__push_iframe */

// ----------------------------------------------------------------------------
static inline int
_py_thread__unwind_frame_stack(py_thread_t* self) {
    raddr_t prev = self->top_frame;

    while (isvalid(prev)) {
        if (fail(_py_thread__push_remote_frame(self, &prev))) {
            log_d("Failed to retrieve frame #%d (from top).", stack_pointer());
            FAIL;
        }
        if (stack_full()) { // GCOV_EXCL_START
            log_w("Invalid frame stack: too tall");
            FAIL;
        } // GCOV_EXCL_STOP
        if (stack_has_cycle()) {
            log_d("Circular frame reference detected");
            FAIL;
        }
    }

    SUCCESS;
}

// ----------------------------------------------------------------------------
static inline int
_py_thread__unwind_iframe_stack(py_thread_t* self, raddr_t iframe_raddr) {
    raddr_t curr = iframe_raddr;

    while (isvalid(curr)) {
        if (fail(_py_thread__push_iframe(self, &curr))) {
            log_d("Failed to retrieve iframe #%d", stack_pointer());
            FAIL;
        }

        if (stack_full()) { // GCOV_EXCL_START
            log_w("Invalid frame stack: too tall");
            FAIL;
        } // GCOV_EXCL_STOP

        if (stack_has_cycle()) {
            log_d("Circular frame reference detected");
            FAIL;
        }
    }

    SUCCESS;
}

// ----------------------------------------------------------------------------
static inline int
_py_thread__unwind_cframe_stack(py_thread_t* self) {
    PyCFrame cframe;

    V_DESC(self->proc->py_v);

    if (fail(copy_py(self->proc->ref, self->top_frame, py_cframe, cframe)))
        FAIL;

    return fail(_py_thread__unwind_iframe_stack(self, V_FIELD(raddr_t, cframe, py_cframe, o_current_frame)));
}

// ---- PUBLIC ----------------------------------------------------------------

// ----------------------------------------------------------------------------
// ----------------------------------------------------------------------------
// Core thread-state read: copies the remote thread state and extracts all
// fields except the datastack chunk.  Declared static inline so that both
// py_thread__read_remote and py_thread__read_with_stack_remote can call it
// without function-call overhead.
static inline int
_py_thread__read_remote(py_thread_t* self, raddr_t addr) {
    py_proc_t* proc = self->proc;

    V_DESC(proc->py_v);

    V_ALLOCA(thread, ts);

    if (fail(copy_remote(proc->ref, addr, ts))) {
        FAIL;
    }

    self->stack       = NULL;
    self->stack_raddr = NULL;
    self->stack_top   = NULL;
    if (V_MIN(3, 11)) {
        self->stack_raddr = V_FIELD(raddr_t, ts, py_thread, o_stack);
        // datastack_top, the end of the part of the chunk in use, follows
        // datastack_chunk on all versions.
        offset_t o_top    = py_v->py_thread.o_stack + sizeof(raddr_t);
        if (o_top + sizeof(raddr_t) <= py_v->py_thread.size)
            self->stack_top = *(raddr_t*)((char*)ts + o_top);
    }

    self->addr      = addr;
    self->top_frame = V_FIELD(raddr_t, ts, py_thread, o_frame);
    self->status    = V_FIELD(tstate_status_t, ts, py_thread, o_status);
    self->next      = V_FIELD(raddr_t, ts, py_thread, o_next) == addr ? NULL : V_FIELD(raddr_t, ts, py_thread, o_next);

#if defined PL_MACOS
    self->tid = V_FIELD(long, ts, py_thread, o_thread_id);
#else
    if (V_MIN(3, 11)) {
        self->tid = V_FIELD(long, ts, py_thread, o_native_thread_id);
    } else {
        self->tid = V_FIELD(long, ts, py_thread, o_thread_id);
    }
#endif
    // threading._active always keys by PyThreadState.thread_id (pthread_t on
    // Linux/macOS, regardless of version). Capture it before any kernel-TID
    // conversion so name resolution can match it correctly.
    self->native_id = V_FIELD(long, ts, py_thread, o_thread_id);
    if (self->tid == 0) {
        set_error(OS, "Cannot retrieve native thread ID information");
        FAIL;
    }
#if defined PL_LINUX
    else {
        if (V_MIN(3, 11)) {
            // We already have the native thread id.  Validate before indexing
            // the bitmap or passing to ptrace.
            if (pargs_native && (uintptr_t)self->tid >= (uintptr_t)max_pid) { // GCOV_EXCL_START
                log_t("native TID %" PRIuPTR " out of range, skipping thread", self->tid);
                FAIL;
            } // GCOV_EXCL_STOP
        } else if (likely(proc->extra->pthread_tid_offset)) {
            // self->tid currently holds the raw pthread_t value from CPython's
            // thread_id field.  Read the pthread struct to recover the real OS
            // TID.  If this read fails (e.g. the Python process is mid-GC and
            // the thread-state data we sampled is transiently inconsistent),
            // skip this thread rather than proceeding with an unresolved tid
            // that would later crash the interrupted-bitmap access.
            if (fail(read_pthread_t(self->proc, (void*)self->tid)))
                FAIL;
            int o     = proc->extra->pthread_tid_offset;
            self->tid = o > 0 ? proc->extra->_pthread_buffer[o] : (pid_t)((pid_t*)proc->extra->_pthread_buffer)[-o];
            if (self->tid >= max_pid || self->tid == 0) {
                log_e("Invalid TID detected");
                self->tid = 0;
                FAIL;
            }
        }
    }
#endif

    SUCCESS;
}

// ----------------------------------------------------------------------------
int
py_thread__read_remote(py_thread_t* self, raddr_t addr) {
    if (!isvalid(self)) { // GCOV_EXCL_START
        set_error(NULL, "Invalid thread pointer");
        FAIL;
    } // GCOV_EXCL_STOP

    return _py_thread__read_remote(self, addr);
}

// ----------------------------------------------------------------------------
static inline void
_py_thread__load_stack(py_thread_t* self) {
    if (!isvalid(self->stack) && isvalid(self->stack_raddr)) {
        self->stack = stack_chunk_new(self->proc->ref, self->stack_raddr, self->stack_top, NULL, 0);
    }
}

// ----------------------------------------------------------------------------
static inline void
_py_thread__load_stack_with(py_thread_t* self, thread_tracker_entry_t* entry) {
    size_t size = self->proc->py_v->py_iframe.size;

    _n_outside = 0;
    for (int i = 0; i < 4 && size <= sizeof(_outside[0]) && isvalid(entry->outside[i]); i++, _n_outside++)
        _outside_read[i] = (mem_chunk_t){entry->outside[i], _outside[i], size};

    if (!isvalid(self->stack_raddr))
        _n_outside = 0;
    else
        self->stack = stack_chunk_new(self->proc->ref, self->stack_raddr, self->stack_top, _outside_read, _n_outside);
    if (!isvalid(self->stack))
        _n_outside = 0;
}

// ----------------------------------------------------------------------------
// The asyncio task the thread is running, read right next to its stack: the
// target keeps running while it is sampled, so reading it any later (e.g. at
// task-scan time) can catch a different task than the one the stack shows,
// whose frames would then be split off for the wrong task (see
// py_asyncio__scan_task_list). It can still happen, just much more rarely.
static inline void
_py_thread__read_asyncio_task(py_thread_t* self) {
    py_proc_t* proc    = self->proc;
    self->asyncio_task = NULL;
    if (!proc->asyncio_debug_found)
        return;

    raddr_t addr = (raddr_t)((char*)self->addr + proc->asyncio_offsets.asyncio_thread_state.asyncio_running_task);
    if (fail(copy_datatype(proc->ref, addr, self->asyncio_task))) // GCOV_EXCL_LINE
        self->asyncio_task = NULL;                                // GCOV_EXCL_LINE
}

// ----------------------------------------------------------------------------
// Read the thread state and immediately perform the top-frame cache check.
// Sets self->is_repeat; if not a repeat, loads the stack chunk right away to
// minimise the window between the thread-state read and the frame data read.
int
py_thread__read_with_stack_remote(py_thread_t* self, raddr_t addr, thread_tracker_t* tracker) {
    if (!isvalid(self)) { // GCOV_EXCL_START
        set_error(NULL, "Invalid thread pointer");
        FAIL;
    } // GCOV_EXCL_STOP

    if (fail(_py_thread__read_remote(self, addr)))
        FAIL;

    self->is_repeat     = false;
    self->stack_hash    = 0;
    self->tracker_entry = NULL;

    if (!isvalid(tracker)) {
        _py_thread__read_asyncio_task(self);
        SUCCESS;
    }

    thread_tracker_entry_t* entry = thread_tracker__get_or_create(tracker, self->tid);
    if (!isvalid(entry))
        SUCCESS; // GCOV_EXCL_LINE

    entry->last_gen  = tracker->sample_gen;
    entry->native_id = self->native_id;

    // Resolve thread name if not yet done (or threading not imported yet).
    if (entry->name_state != NAME_RESOLVED && isvalid(self->proc->current_interp_state)) {
        py_thread__resolve_name(
            self->proc->ref, self->proc->istate_raddr, self->proc->current_interp_state, entry, self->proc->py_v
        );
    }

    _py_thread__load_stack_with(self, entry);
    _py_thread__read_asyncio_task(self);

    self->tracker_entry = entry;
    self->stack_hash    = _py_thread__stack_id(self, entry);
    self->is_repeat     = self->stack_hash && self->stack_hash == entry->stack_hash;

    SUCCESS;
}

// ----------------------------------------------------------------------------
int
py_thread__next(py_thread_t* self, thread_tracker_t* tracker) {
    V_DESC(self->proc->py_v);

    if (V_MIN(3, 11)) {
        stack_chunk__destroy(self->stack);
        self->stack = NULL;
    }

    if (!isvalid(self->next))
        STOP(ITEREND);

    log_t("Found next thread");

    return isvalid(tracker) ? py_thread__read_with_stack_remote(self, self->next, tracker)
                            : py_thread__read_remote(self, self->next);
}

// ----------------------------------------------------------------------------
void
py_thread__unwind(py_thread_t* self) {
    bool error = false;

    // Platform-specific native stack unwinding dispatch.
    // Each platform header defines _py_thread__unwind_native which handles
    // the is_interrupted check, kernel stack, and native frame unwinding.
    if (pargs_native) {
        _py_thread__unwind_native(self, &error);

        if (stack_native_top() == (frame_t*)EVAL_FRAME_MAGIC) {
            // Sentinel present: consume it so the emit loop only sees real frames.
            (void)stack_native_pop();
        } else {
            // _PyEval_EvalFrameDefault was not found on the native stack.  The
            // thread is momentarily outside the eval loop (GIL handoff,
            // C-extension call chain that doesn't pass through the eval frame
            // at this instant), so no Python frames are emitted.  Don't repeat
            // this stack, nor have the next one repeat it, to avoid cascading
            // empty stacks via MOJO_STACK_REPEAT.
            self->is_repeat  = false;
            self->stack_hash = 0;
        }
    }

    V_DESC(self->proc->py_v);

    // Clear the Python stack state before any Python stack unwinding.
    stack_reset();

    if (self->is_repeat) {
        // The stack is the same as the one last emitted in full, so we can
        // skip unwinding and just push a repeat marker.
        stack_py_push_repeat();
    } else if (isvalid(self->top_frame)) {
        // Ensure the stack chunk is loaded before unwinding
        _py_thread__load_stack(self);

        if (V_MIN(3, 13)) {
            if (fail(_py_thread__unwind_iframe_stack(self, self->top_frame))) {
                error = true;
            }
        } else if (V_MIN(3, 11)) {
            if (fail(_py_thread__unwind_cframe_stack(self))) {
                error = true;
            }
        } else {
            if (fail(_py_thread__unwind_frame_stack(self))) {
                error = true;
            }
        }
    }

    if (fail(_py_thread__resolve_thread_py_stack(self))) {
        error = true;
    }

    // A stack is only repeated if it was emitted in full.
    if (isvalid(self->tracker_entry))
        self->tracker_entry->stack_hash = error ? 0 : self->stack_hash;

    if (error)
        stats_count_error();
}

// ----------------------------------------------------------------------------
int
py_thread__resolve_task_stack(py_thread_t* self) {
    return fail(_py_thread__resolve_task_py_stack(self));
}

// ----------------------------------------------------------------------------
// Moves the leaf-ward prefix of self's already-unwound _stack, from index 0
// up to and including `boundary`, into _task_stack, shifting the rest down
// to index 0.
//
// Used when a task on this thread is caught EXECUTING: its own portion of
// the thread's live chain belongs to the task, not the thread (see
// py_asyncio.c's is_executing branch).
//
// Python-only: never called in native mode, since asyncio_debug_found is never
// set while pargs_native -- native mode's own EVAL_FRAME_MAGIC/CFRAME_MAGIC
// pairing isn't reliable enough on every build to trust a split derived from
// it.
//
// @return true if boundary was found and the split performed, false
//         otherwise (best-effort -- the stack is left untouched).
bool
py_thread__split_task_stack_at(py_thread_t* self, raddr_t boundary) {
    (void)self; // _stack is that thread's own -- nothing else needed here

    ssize_t stack_cut = stack_py_find_origin(boundary);
    if (stack_cut < 0)
        return false;

    for (ssize_t i = 0; i <= stack_cut; i++)
        if (!task_stack_full())
            _task_stack->base[_task_stack->pointer++] = _stack->base[i];

    stack_py_shift_left(stack_cut);

    return true;
}

// ----------------------------------------------------------------------------
int
py_thread_allocate(void) {
    if (isvalid(_stack)) // GCOV_EXCL_LINE
        SUCCESS;         // GCOV_EXCL_LINE

    if (fail(stack_allocate(MAX_STACK_SIZE))) { // GCOV_EXCL_START
        FAIL;
    } // GCOV_EXCL_STOP

    if (fail(task_stack_allocate(MAX_TASK_STACK_SIZE))) { // GCOV_EXCL_START
        FAIL;
    } // GCOV_EXCL_STOP

    max_pid = pid_max() + 1;

    if (fail(_py_thread_allocate_native()))
        FAIL;

    SUCCESS;
}

// ----------------------------------------------------------------------------
void
py_thread_free(void) {
#ifdef DEBUG
    if (_stack_chunk_count) {
        log_d(
            "Stack chunk hit ratio: %d/%d (%0.2f%%)\n", _stack_chunk_count - _stack_chunk_misses, _stack_chunk_count,
            (_stack_chunk_count - _stack_chunk_misses) * 100.0 / _stack_chunk_count
        );
    }
#endif

    stack_deallocate();
    task_stack_deallocate();
    stack_chunk__free_scratch();

    _py_thread_free_native();
}
