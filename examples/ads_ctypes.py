"""ads_ctypes.py -- a minimal Python binding for ADS, written the safe way.

Any hand-written binding mirrors C structs, and a stale mirror is not a
missing field, it is memory corruption (the library writes sizeof(struct)
bytes into the buffer you hand it). So load() asks the library for its own
struct size and field offsets (ADS_MessageSize / ADS_MessageFieldOffset,
added in ABI 4) and refuses to proceed on any mismatch.
"""
import ctypes, os

class ADSMessage(ctypes.Structure):          # mirror of include/ads.h
    _fields_ = [("to", ctypes.c_uint8), ("from_", ctypes.c_uint8),
                ("dbid", ctypes.c_uint8), ("drid", ctypes.c_uint8),
                ("verb", ctypes.c_char * 20), ("fn", ctypes.c_char * 40),
                ("type", ctypes.c_char * 12), ("key", ctypes.c_char * 36),
                ("value", ctypes.c_void_p), ("value_len", ctypes.c_uint32)]

ADS_OK, ADS_ERR_NOT_FOUND, ADS_MODE_DYNAMIC = 0, -2, 1

def load(path):
    lib = ctypes.CDLL(os.path.abspath(path))
    lib.ADS_MessageSize.restype = ctypes.c_uint32
    lib.ADS_MessageFieldOffset.restype = ctypes.c_int32
    lib.ADS_MessageFieldOffset.argtypes = [ctypes.c_char_p]
    if lib.ADS_MessageSize() != ctypes.sizeof(ADSMessage):
        raise RuntimeError(f"ADSMessage size mismatch: library {lib.ADS_MessageSize()}, binding {ctypes.sizeof(ADSMessage)}")
    for name, *_ in ADSMessage._fields_:
        c = "from" if name == "from_" else name
        if lib.ADS_MessageFieldOffset(c.encode()) != getattr(ADSMessage, name).offset:
            raise RuntimeError(f"ADSMessage.{c} offset mismatch")
    i64, u8, u32 = ctypes.c_int64, ctypes.c_uint8, ctypes.c_uint32
    lib.ADS_ShortenKey.restype = ctypes.c_char_p
    lib.ADS_ShortenKey.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
    lib.ADS_Attach.argtypes = [i64]
    lib.ADS_Destroy.argtypes = [i64]
    lib.ADS_Send.argtypes = [i64, u8, u8, u8, u8, ctypes.c_char_p, ctypes.c_char_p,
                             ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, u32]
    lib.ADS_Receive.argtypes = [i64, u8, u8, ctypes.POINTER(ADSMessage)]
    lib.ADS_FreeMessage.argtypes = [ctypes.POINTER(ADSMessage)]
    return lib


def shorten_key(lib, name):
    """The key ADS stores/returns for `name` (long names are hashed to 35 chars).
    Use it to test a received key: msg.key == shorten_key(lib, "my_long_name")."""
    buf = ctypes.create_string_buffer(36)
    return lib.ADS_ShortenKey(name.encode(), buf).decode()
