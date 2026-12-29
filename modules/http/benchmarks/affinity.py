"""Windows process placement for the serial HTTP comparison runner."""
import ctypes as c
from ctypes import wintypes as w
from contextlib import contextmanager
import subprocess


@contextmanager
def inherit(mask):
    kernel = c.WinDLL("kernel32", use_last_error=True)
    get = kernel.GetProcessAffinityMask
    get.argtypes = [w.HANDLE, c.POINTER(c.c_size_t), c.POINTER(c.c_size_t)]
    get.restype = w.BOOL
    set_mask = kernel.SetProcessAffinityMask
    set_mask.argtypes = [w.HANDLE, c.c_size_t]
    set_mask.restype = w.BOOL
    current = w.HANDLE(-1)
    original, system = c.c_size_t(), c.c_size_t()
    if not get(current, c.byref(original), c.byref(system)):
        raise c.WinError(c.get_last_error())
    if not mask or mask & original.value != mask:
        raise ValueError("invalid affinity")
    if not set_mask(current, mask):
        raise c.WinError(c.get_last_error())
    try:
        yield
    finally:
        if not set_mask(current, original):
            raise c.WinError(c.get_last_error())


@contextmanager
def launch(args, env, mask):
    # Windows inherits the parent's affinity at creation, before runtime startup.
    with inherit(mask):
        proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                env=env, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
    with proc:
        try:
            yield proc
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
