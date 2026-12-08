import ctypes, json

lib = ctypes.CDLL("./libads.so")

class ADSMessage(ctypes.Structure):
    _fields_ = [
        ("to", ctypes.c_uint8), ("from_", ctypes.c_uint8),
        ("dbid", ctypes.c_uint8), ("drid", ctypes.c_uint8),
        ("verb", ctypes.c_char * 20),
        ("fn", ctypes.c_char * 40),
        ("type", ctypes.c_char * 24),
        ("key", ctypes.c_char * 24),
        ("value", ctypes.c_void_p),
        ("value_len", ctypes.c_uint32),
    ]

lib.ADS_Attach.argtypes = [ctypes.c_int64]
lib.ADS_ReceiveByKey.argtypes = [ctypes.c_int64, ctypes.c_char_p, ctypes.POINTER(ADSMessage)]
lib.ADS_FreeMessage.argtypes = [ctypes.POINTER(ADSMessage)]

REGION_ID = 777

# The sender already called ADS_Create -- we're not the owner, so we
# ADS_Attach to join the existing region instead. (Calling ADS_Create here
# now would fail with ADS_ERR_ALREADY_EXISTS while the sender's region is
# still alive.)
rc = lib.ADS_Attach(REGION_ID)
print("receiver: ADS_Attach ->", rc)

msg = ADSMessage()
rc = lib.ADS_ReceiveByKey(REGION_ID, b"temperature_reading", ctypes.byref(msg))
print("receiver: ADS_ReceiveByKey ->", rc)

if rc == 0:
    raw = ctypes.string_at(msg.value, msg.value_len)
    data = json.loads(raw.split(b"\x00", 1)[0])
    print("receiver: got", data, "from participant", msg.to, "key =", msg.key.decode())
    lib.ADS_FreeMessage(ctypes.byref(msg))
