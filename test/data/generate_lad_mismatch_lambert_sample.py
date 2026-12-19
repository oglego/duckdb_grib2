"""Regenerate test/data/lad_mismatch_lambert.grib2: a real HRRR message whose LaD is not a standard parallel.

The source is the smallest real message in fixtures/ (188 bytes, a constant field on the HRRR Lambert conformal grid,
LaD = Latin1 = Latin2 = 38.5 degrees). Only LaD (section 3, octets 48-51, in millionths of a degree) is changed, to 40.
Dx and Dy are lengths at LaD, but the extension places cells with them as lengths on the projection plane, which is only
correct at a standard parallel. The extension must refuse such a grid instead of spacing the cells slightly wrongly.

Run from the repository root. No dependencies.
"""

SRC = "fixtures/hrrr_msg90_csnow_simple_const.grib2"
OUT = "test/data/lad_mismatch_lambert.grib2"

data = bytearray(open(SRC, "rb").read())
assert data[:4] == b"GRIB" and data[-4:] == b"7777"
pos, changed = 16, False
while pos + 5 <= len(data) - 4:
    length = int.from_bytes(data[pos : pos + 4], "big")
    number = data[pos + 4]
    if number == 3:
        template = int.from_bytes(data[pos + 12 : pos + 14], "big")
        assert template == 30, "expected grid template 3.30 (Lambert conformal), found %d" % template
        lad = int.from_bytes(data[pos + 47 : pos + 51], "big")
        latin1 = int.from_bytes(data[pos + 65 : pos + 69], "big")
        assert lad == latin1 == 38500000, "expected LaD = Latin1 = 38.5 degrees"
        data[pos + 47 : pos + 51] = (40000000).to_bytes(4, "big")
        changed = True
        break
    pos += length
assert changed, "no grid definition section found"
open(OUT, "wb").write(data)
print("wrote", OUT, len(data), "bytes")
