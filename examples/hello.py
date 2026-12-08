"""hello.py -- Python half of the Hello World. See hello_c.c.
   python3 examples/hello.py build/libads.so"""
import ctypes, sys, time
from ads_ctypes import load, ADSMessage, ADS_OK, ADS_ERR_NOT_FOUND

lib, m = load(sys.argv[1]), ADSMessage()
while lib.ADS_Attach(7) == ADS_ERR_NOT_FOUND: time.sleep(0.001)    # wait for C to create it
while lib.ADS_Receive(7, 1, 1, ctypes.byref(m)) != ADS_OK: time.sleep(0.001)
print("Python: got:", ctypes.string_at(m.value, m.value_len - 1).decode())
lib.ADS_FreeMessage(ctypes.byref(m))
lib.ADS_Send(7, 0, 1, 1, 2, b"reply", b"hello", b"string", b"msg", b"Hello from Python", 18)
lib.ADS_Destroy(7)                                                   # detach
