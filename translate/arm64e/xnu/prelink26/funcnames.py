"""C strings an Apple kernel function addresses (ADRP then ADD): a function that passes its own __func__ to panic or
an assert names itself (thread_call_enter1_delayed's "thread_call_enter1_delayed")."""
import bisect
import struct


def _signed(value, bits):
    return value - (1 << bits) if value & (1 << (bits - 1)) else value


def strings(kc, fstarts, a):
    i = bisect.bisect_right(fstarts, a)
    end = min(fstarts[i] if i < len(fstarts) else a + 4, a + 0x2000)
    at = kc.va2off(a)
    count = (end - a) // 4
    if at is None or count <= 0:
        return set()
    d = kc.d
    va2off = kc.va2off
    words = struct.unpack_from("<%dI" % count, d, at)
    pages, out = {}, set()
    for idx, w in enumerate(words):
        if w & 0x9F000000 == 0x90000000:
            pc = a + 4 * idx
            pages[w & 31] = (pc & ~0xFFF) + (_signed(((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2), 21) << 12)
        elif w & 0xFF800000 == 0x91000000 and (w >> 5) & 31 in pages:
            target = pages[(w >> 5) & 31] + ((w >> 10) & 0xFFF)
            off = va2off(target)
            if off is None:
                continue
            stop = d.find(b"\0", off, off + 128)
            text = d[off:stop] if stop > off else b""
            if text and all(0x21 <= c < 0x7F for c in text):
                out.add(text.decode())
    return out
