import ctypes, json, sys

lib = ctypes.CDLL("./libads.so")

lib.ADS_Create.argtypes = [ctypes.c_int64, ctypes.c_int, ctypes.c_uint64]
lib.ADS_Send.argtypes = [ctypes.c_int64, ctypes.c_uint8, ctypes.c_uint8,
                          ctypes.c_uint8, ctypes.c_uint8,
                          ctypes.c_char_p, ctypes.c_char_p,
                          ctypes.c_char_p, ctypes.c_char_p,
                          ctypes.c_void_p, ctypes.c_uint32]
lib.ADS_Send.restype = ctypes.c_int32

REGION_ID = 777
ADS_MODE_STATIC = 0

rc = lib.ADS_Create(REGION_ID, ADS_MODE_STATIC, 1024 * 1024)
print("sender: ADS_Create ->", rc)

payload = json.dumps({"temp_c": 21.5, "sensor": "kitchen"}).encode("utf-8") + b"\x00"

addr = lib.ADS_Send(REGION_ID,
                     1, 0,        # to, from
                     0, 0,        # dbid, drid -> auto-assign
                     b"notify", b"reading",
                     b"json", b"temperature_reading",
                     payload, len(payload))
print(f"sender: sent to address {(addr >> 8) & 0xFF}:{addr & 0xFF}")
