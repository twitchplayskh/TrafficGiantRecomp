"""Copy all resources of the original exe into the recompiled exe (UpdateResource)."""
import sys, ctypes, pefile
from ctypes import wintypes as W
src, dst = sys.argv[1], sys.argv[2]
k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.BeginUpdateResourceW.restype = W.HANDLE
k32.BeginUpdateResourceW.argtypes = [W.LPCWSTR, W.BOOL]
k32.UpdateResourceW.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_void_p, W.WORD, ctypes.c_void_p, W.DWORD]
k32.EndUpdateResourceW.argtypes = [W.HANDLE, W.BOOL]
pe = pefile.PE(src)
h = k32.BeginUpdateResourceW(dst, False)
assert h, ctypes.get_last_error()
keep = []
def key(e):
    if e.name is not None:
        s = ctypes.create_unicode_buffer(str(e.name)); keep.append(s); return ctypes.cast(s, ctypes.c_void_p)
    return ctypes.c_void_p(e.id)
n = 0
for t in pe.DIRECTORY_ENTRY_RESOURCE.entries:
    for nm in t.directory.entries:
        for lg in nm.directory.entries:
            d = lg.data.struct
            data = pe.get_data(d.OffsetToData, d.Size)
            buf = ctypes.create_string_buffer(data, len(data)); keep.append(buf)
            ok = k32.UpdateResourceW(h, key(t), key(nm), lg.id, buf, len(data))
            assert ok, ctypes.get_last_error()
            n += 1
assert k32.EndUpdateResourceW(h, False), ctypes.get_last_error()
print("copied", n, "resources")
