// Test shim for src/py_string.h: build fake str objects in local memory and
// read them back with _string_remote, using this process as the target.

#include <string.h>

#include "../../src/py_string.h"

#if defined PL_MACOS
#define SELF mach_task_self()
#elif defined PL_WIN
#define SELF GetCurrentProcess()
#else
#define SELF getpid()
#endif

static char object[256 + 4096 * 4];
static char legacy_data[4096 * 4];

// Read a fake str with the layout of Python 3.<minor> (free-threaded if ft)
// holding length characters of kind bytes each. Legacy (non-compact) strings
// keep their characters in a separate buffer.
char*
string_remote(int minor, int ft, int kind, int compact, int ascii, const void* chars, long length) {
    python_v py_v = {0};
    py_v.major    = 3;
    py_v.minor    = minor;

    size_t  size = length * kind;
    char*   data = NULL;
    raddr_t any  = (raddr_t)legacy_data;

    memset(object, 0, sizeof(object));

    if (minor < 13) {
        PyUnicodeObject* u = (PyUnicodeObject*)object;
        if (minor == 12) {
            u->v3_12._base._base.length        = length;
            u->v3_12._base._base.state.kind    = kind;
            u->v3_12._base._base.state.compact = compact;
            u->v3_12._base._base.state.ascii   = ascii;
            u->v3_12.data.any                  = any;
            data = object + (ascii ? sizeof(u->v3_12._base._base) : sizeof(u->v3_12._base));
        } else {
            u->v3._base._base.length        = length;
            u->v3._base._base.state.kind    = kind;
            u->v3._base._base.state.compact = compact;
            u->v3._base._base.state.ascii   = ascii;
            u->v3._base._base.state.ready   = 1;
            u->v3.data.any                  = any;
            data                            = object + (ascii ? sizeof(u->v3._base._base) : sizeof(u->v3._base));
        }
    } else {
        // PyObject header, then length, hash and the 8-byte state.
        ssize_t header                     = ft ? 32 : 16;
        py_v.py_object_size                = header;
        py_v.py_unicode.o_length           = header;
        py_v.py_unicode.ascii_size         = header + 24;
        py_v.py_unicode.ft_interned_byte   = ft && minor >= 14;
        py_v.py_unicode.ft_state_kind_byte = -1;

        *(ssize_t*)(object + header) = length;
        char* state                  = object + header + 16;
        if (py_v.py_unicode.ft_interned_byte)
            state[1] = kind | (compact << 3) | (ascii << 4);
        else
            *(uint32_t*)state = (kind << 2) | (compact << 5) | (ascii << 6);

        char* after_ascii   = object + py_v.py_unicode.ascii_size;
        char* after_compact = after_ascii + 16;
        if (compact)
            data = ascii ? after_ascii : after_compact;
        else
            *(raddr_t*)after_compact = any;
    }

    memcpy(compact ? data : legacy_data, chars, size);

    return _string_remote(SELF, (raddr_t)object, &py_v);
}
