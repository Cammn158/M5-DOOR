"""Minimal ctypes binding for libopus (Debian package: libopus0)."""
import ctypes
import ctypes.util
import os

_OK = 0
_APPLICATION_VOIP = 2048
_SET_BITRATE = 4002
_MAX_PACKET = 1500


def _load():
    name = os.environ.get("OPUS_LIB") or ctypes.util.find_library("opus") or "libopus.so.0"
    lib = ctypes.CDLL(name)
    lib.opus_encoder_create.restype = ctypes.c_void_p
    lib.opus_encoder_create.argtypes = [ctypes.c_int32, ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
    lib.opus_encode.restype = ctypes.c_int32
    lib.opus_encode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_int32]
    lib.opus_encoder_destroy.argtypes = [ctypes.c_void_p]
    lib.opus_decoder_create.restype = ctypes.c_void_p
    lib.opus_decoder_create.argtypes = [ctypes.c_int32, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
    lib.opus_decode.restype = ctypes.c_int
    lib.opus_decode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int32, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
    lib.opus_decoder_destroy.argtypes = [ctypes.c_void_p]
    return lib


_lib = None


def lib():
    global _lib
    if _lib is None:
        _lib = _load()
    return _lib


class Encoder:
    """Mono PCM16 to Opus."""

    def __init__(self, rate: int, bitrate: int = 24000):
        err = ctypes.c_int()
        self._st = lib().opus_encoder_create(rate, 1, _APPLICATION_VOIP, ctypes.byref(err))
        if err.value != _OK:
            raise RuntimeError(f"opus_encoder_create failed ({err.value})")
        # opus_encoder_ctl is variadic, so its arguments are cast explicitly.
        lib().opus_encoder_ctl(ctypes.c_void_p(self._st), ctypes.c_int(_SET_BITRATE), ctypes.c_int(bitrate))
        self._out = ctypes.create_string_buffer(_MAX_PACKET)

    def encode(self, pcm: bytes) -> bytes:
        n = lib().opus_encode(self._st, pcm, len(pcm) // 2, self._out, _MAX_PACKET)
        if n < 0:
            raise RuntimeError(f"opus_encode failed ({n})")
        return self._out.raw[:n]

    def __del__(self):
        if getattr(self, "_st", None):
            lib().opus_encoder_destroy(self._st)


class Decoder:
    """Opus to mono PCM16."""

    def __init__(self, rate: int):
        err = ctypes.c_int()
        self._st = lib().opus_decoder_create(rate, 1, ctypes.byref(err))
        if err.value != _OK:
            raise RuntimeError(f"opus_decoder_create failed ({err.value})")
        self._max = rate * 120 // 1000  # longest Opus packet is 120 ms
        self._out = ctypes.create_string_buffer(self._max * 2)

    def decode(self, packet: bytes) -> bytes:
        n = lib().opus_decode(self._st, packet, len(packet), self._out, self._max, 0)
        if n < 0:
            raise RuntimeError(f"opus_decode failed ({n})")
        return self._out.raw[:n * 2]

    def __del__(self):
        if getattr(self, "_st", None):
            lib().opus_decoder_destroy(self._st)
