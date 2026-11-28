"""Read a GCC C++ linkage name as a source-level name, including its declaring scope."""
from __future__ import annotations

import ctypes
from functools import cache, lru_cache


@cache
def _abi():
    library = ctypes.CDLL("libstdc++.so.6")
    decode = library.__cxa_demangle
    decode.argtypes = [ctypes.c_char_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)]
    # __cxa_demangle allocates the result with malloc. Keep its address until free.
    decode.restype = ctypes.c_void_p
    release = ctypes.CDLL(None).free
    release.argtypes = [ctypes.c_void_p]
    release.restype = None
    return decode, release


@lru_cache(maxsize=8192)
def demangle(name: str) -> str:
    """Return the demangled name or the input if it is not an Itanium C++ linkage name."""
    if not name.startswith("_Z"):
        return name
    decode, release = _abi()
    status = ctypes.c_int()
    ptr = decode(name.encode("utf-8"), None, None, ctypes.byref(status))
    if not ptr:
        if status.value == -2:
            return name
        raise ValueError(f"decoding the C++ symbol {name} failed (ABI status {status.value})")
    try:
        return ctypes.string_at(ptr).decode("utf-8")
    finally:
        release(ptr)
