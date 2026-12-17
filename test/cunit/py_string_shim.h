// Test shim for src/py_string.h. Keep the declarations simple: this file is
// parsed by pycparser to expose the functions via ctypes.

char*
string_remote(int minor, int ft, int kind, int compact, int ascii, const void* chars, long length);
