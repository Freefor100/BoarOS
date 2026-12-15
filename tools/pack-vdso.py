"""Pack the single load segment of a 64-bit little-endian vDSO for embedding."""
from pathlib import Path
import struct
import sys

src, dst, limit = sys.argv[1:]
image = bytearray(Path(src).read_bytes())
phoff, = struct.unpack_from('<Q', image, 32)
stride, count = struct.unpack_from('<HH', image, 54)
headers = (struct.unpack_from('<IIQQQQQQ', image, phoff + i * stride)
           for i in range(count))
loads = [ph for ph in headers if ph[0] == 1]
if len(loads) != 1 or loads[0][2:4] != (0, 0) or loads[0][6] > int(limit):
    raise SystemExit('expected a single page at offset and address zero')
# Symbol lookup uses PT_DYNAMIC. Keep the section table in the build's
# shared object for analysis, but omit its non-mapped tail from the guest.
struct.pack_into('<Q', image, 40, 0)      # e_shoff
struct.pack_into('<HHH', image, 58, 0, 0, 0)
Path(dst).write_bytes(image[:loads[0][5]])
