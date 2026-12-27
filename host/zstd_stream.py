# SPDX-License-Identifier: GPL-2.0-only
"""Streaming .pkg.tar.zst reader for hosts without the zstd command."""
from contextlib import contextmanager
import io

try:
    from compression import zstd as _stdlib  # Python 3.14+
except ImportError:
    _stdlib = None

MAX_OUTPUT = 512 << 20
WINDOW_LOG = 27  # Bound the decoder window to 128 MiB.
CHUNK = 65536


@contextmanager
def _native(src):
    """Use the stable libzstd streaming ABI. Each reader owns its DStream."""
    try:
        import ctypes as c
        lib = c.CDLL("libzstd.so.1")
    except (ImportError, OSError) as exc:
        raise OSError("Install zstd or libzstd.so.1 on the host") from exc

    class Buffer(c.Structure):
        _fields_ = [("data", c.c_void_p), ("size", c.c_size_t), ("pos", c.c_size_t)]

    def bind(name, result, *parameters):
        try:
            fn = getattr(lib, name)
        except AttributeError as exc:
            raise OSError("Update the host libzstd library") from exc
        fn.argtypes = parameters
        fn.restype = result
        return fn

    create = bind("ZSTD_createDStream", c.c_void_p)
    init = bind("ZSTD_initDStream", c.c_size_t, c.c_void_p)
    release = bind("ZSTD_freeDStream", c.c_size_t, c.c_void_p)
    configure = bind("ZSTD_DCtx_setParameter", c.c_size_t, c.c_void_p, c.c_int, c.c_int)
    decode = bind("ZSTD_decompressStream", c.c_size_t, c.c_void_p,
                  c.POINTER(Buffer), c.POINTER(Buffer))
    failed = bind("ZSTD_isError", c.c_uint, c.c_size_t)

    def check(code):
        if failed(code):
            raise ValueError("Could not read package: invalid zstd stream or unsupported window")
        return code

    storage = c.create_string_buffer(CHUNK)
    inp = Buffer(c.addressof(storage), 0, 0)
    frame_end = False
    state = create()
    if not state:
        raise OSError("Could not allocate zstd decoder")
    try:
        check(init(state))
        check(configure(state, 100, WINDOW_LOG))  # ZSTD_d_windowLogMax

        def readinto(view):
            nonlocal frame_end
            out = Buffer(c.addressof(c.c_ubyte.from_buffer(view)), len(view), 0)
            while True:
                if inp.pos == inp.size:
                    inp.pos = 0
                    inp.size = src.readinto(storage)
                    if not inp.size and frame_end:
                        return 0
                before = inp.pos
                # A full previous output buffer can leave bytes in the
                # decoder. Flush them even when the file is at physical EOF.
                frame_end = check(decode(state, c.byref(out), c.byref(inp))) == 0
                if out.pos > len(view) or not before <= inp.pos <= inp.size:
                    raise ValueError("Could not read package: invalid zstd buffer position")
                if out.pos:
                    return out.pos
                if not inp.size:
                    if frame_end:
                        return 0
                    raise EOFError("Truncated zstd stream")
                if inp.pos == before:
                    raise ValueError("Could not read package: stalled zstd decoder")

        yield readinto
    finally:
        check(release(state))


@contextmanager
def _decoder(src):
    if _stdlib is None:
        with _native(src) as readinto:
            yield readinto
    else:
        options = {_stdlib.DecompressionParameter.window_log_max: WINDOW_LOG}
        try:
            with _stdlib.ZstdFile(src, "rb", options=options) as stream:
                yield stream.readinto
        except _stdlib.ZstdError as exc:
            raise ValueError("Could not read package: invalid zstd stream or unsupported window") from exc


class _Limited(io.RawIOBase):
    def __init__(self, decode):
        super().__init__()
        self.decode = decode
        self.left = MAX_OUTPUT

    def readable(self):
        return True

    def readinto(self, buf):
        if self.closed:
            raise ValueError("Closed zstd stream")
        if not buf:
            return 0
        # At the exact limit, allow only a final EOF/checksum probe.
        size = min(CHUNK, self.left or 1)
        n = self.decode(memoryview(buf).cast("B")[:size])
        if n > self.left:
            raise ValueError("Pacman archive too large: zstd output limit exceeded")
        self.left -= n
        return n


@contextmanager
def open_zstd(path):
    """Yield a buffered binary reader. Drain to EOF to validate every frame."""
    with open(path, "rb") as src:
        if not src.peek(1):
            raise EOFError("Empty zstd input")
        with _decoder(src) as decode:
            with io.BufferedReader(_Limited(decode), buffer_size=CHUNK) as stream:
                yield stream
