#!/usr/bin/env python3
"""Seeds of fuzz_tds_tokens, fuzz_row_stager and fuzz_returning_parser: every width a wire type has, and its refused
neighbours (spec 103 D2, D3).

    fuzz/gen_type_seeds.py                 writes fuzz/corpus/{tds_tokens,returning_parser}/d2_*
    fuzz/gen_type_seeds.py --matrix DIR    every wire type into every catalog type, for returning_parser (not committed)

fuzz_row_stager replays tds_tokens' corpus too, so the streams are kept there once. The bytes are MS-TDS 2.2.7.4's.
"""
import os
import struct
import sys

COLLATION = bytes([0x09, 0x04, 0xD0, 0x00, 0x34])  # SQL_Latin1_General_CP1_CI_AS


def u16(text):
    return text.encode("utf-16-le")


def byte_len(*values):
    return [bytes([len(v)]) + v for v in values]


def short_len(*values):
    return [struct.pack("<H", len(v)) + v for v in values]


# name: (TYPE_INFO, two values as a ROW token holds them, the NULL marker or None)
WIRE = {
    "tinyint": (b"\x30", [b"\x65", b"\xff"], None),
    "bit": (b"\x32", [b"\x01", b"\x00"], None),
    "smallint": (b"\x34", [struct.pack("<h", 101), b"\xff\xff"], None),
    "int": (b"\x38", [struct.pack("<i", 101), b"\xff" * 4], None),
    "smalldatetime": (b"\x3a", [struct.pack("<HH", 45000, 600), b"\xff" * 4], None),
    "real": (b"\x3b", [struct.pack("<f", 1.5), struct.pack("<f", -2)], None),
    "money": (b"\x3c", [struct.pack("<iI", 0, 15000), b"\xff" * 8], None),
    "datetime": (b"\x3d", [struct.pack("<iI", 45000, 300), b"\xff" * 8], None),
    "float": (b"\x3e", [struct.pack("<d", 1.5), struct.pack("<d", -2)], None),
    "smallmoney": (b"\x7a", [struct.pack("<i", 15000), b"\xff" * 4], None),
    "bigint": (b"\x7f", [struct.pack("<q", 101), b"\xff" * 8], None),
    "date": (b"\x28", byte_len(b"\x01\x02\x0a", b"\x00\x00\x00"), b"\x00"),
    "guid16": (b"\x24\x10", byte_len(bytes(range(16)), b"\xff" * 16), b"\x00"),
    "bitn1": (b"\x68\x01", byte_len(b"\x01", b"\x00"), b"\x00"),
    "decimal5_9_2": (b"\x6a\x05\x09\x02", byte_len(b"\x01" + struct.pack("<I", 12345), b"\x00\xff\xff\x00\x00"), b"\x00"),
    "decimal9_18_2": (b"\x6a\x09\x12\x02", byte_len(b"\x01" + struct.pack("<Q", 12345), b"\x00" + b"\x01" * 8), b"\x00"),
    "decimal13_28_0": (b"\x6c\x0d\x1c\x00", byte_len(b"\x01" + b"\x02" * 12, b"\x00" + b"\x01" * 12), b"\x00"),
    "decimal17_38_0": (b"\x6c\x11\x26\x00", byte_len(b"\x01" + b"\x02" * 16, b"\x00" + b"\x01" * 16), b"\x00"),
    "varchar": (b"\xa7\x14\x00" + COLLATION, short_len(b"abc", b"\x80\xff"), b"\xff\xff"),
    "nvarchar": (b"\xe7\x14\x00" + COLLATION, short_len(u16("abc"), u16("\u0436\U0001f600")), b"\xff\xff"),
    "varbinary": (b"\xa5\x14\x00", short_len(b"\x01\x02", b"\x00" * 20), b"\xff\xff"),
}
for size in (1, 2, 4, 8):
    WIRE["intn%d" % size] = (bytes([0x26, size]), byte_len(b"\x65" + b"\x00" * (size - 1), b"\xff" * size), b"\x00")
for name, type_id, size, value in (
    ("floatn4", 0x6D, 4, struct.pack("<f", 1.5)),
    ("floatn8", 0x6D, 8, struct.pack("<d", 1.5)),
    ("moneyn4", 0x6E, 4, struct.pack("<i", 15000)),
    ("moneyn8", 0x6E, 8, struct.pack("<iI", 0, 15000)),
    ("datetimn4", 0x6F, 4, struct.pack("<HH", 45000, 600)),
    ("datetimn8", 0x6F, 8, struct.pack("<iI", 45000, 300)),
):
    WIRE[name] = (bytes([type_id, size]), byte_len(value, b"\x01" * size), b"\x00")
for scale, size in ((0, 3), (3, 4), (7, 5)):
    WIRE["time_%d" % scale] = (bytes([0x29, scale]), byte_len(b"\x05" + b"\x00" * (size - 1), b"\x01" * size), b"\x00")
    WIRE["datetime2_%d" % scale] = (
        bytes([0x2A, scale]), byte_len(b"\x05" + b"\x00" * (size - 1) + b"\x01\x02\x0a", b"\x01" * (size + 3)), b"\x00")
    WIRE["datetimeoffset_%d" % scale] = (
        bytes([0x2B, scale]), byte_len(b"\x05" + b"\x00" * (size - 1) + b"\x01\x02\x0a\x3c\x00", b"\x01" * (size + 5)),
        b"\x00")

# A width, precision or scale its type does not have: refused at COLMETADATA.
REFUSED = {
    "intn0": b"\x26\x00", "intn3": b"\x26\x03", "intn5": b"\x26\x05", "intn9": b"\x26\x09", "intn255": b"\x26\xff",
    "bitn0": b"\x68\x00", "bitn2": b"\x68\x02", "floatn5": b"\x6d\x05", "moneyn5": b"\x6e\x05",
    "datetimn5": b"\x6f\x05", "guid15": b"\x24\x0f", "guid17": b"\x24\x11", "decimal4": b"\x6a\x04\x09\x02",
    "decimal_p39": b"\x6a\x11\x27\x00", "decimal_p0": b"\x6a\x05\x00\x00", "decimal_s10_p9": b"\x6a\x05\x09\x0a",
    "time_8": b"\x29\x08", "datetime2_8": b"\x2a\x08", "datetimeoffset_255": b"\x2b\xff",
}

# fuzz_returning_parser's TargetType() by index.
TARGETS = ["wire", "boolean", "utinyint", "smallint", "integer", "bigint", "double", "decimal18_2", "decimal38_0",
           "varchar", "blob", "uuid", "timestamp", "decimal10_4"]


def colmetadata(infos):
    out = b"\x81" + struct.pack("<H", len(infos))
    for i, info in enumerate(infos):
        name = u16("c%d" % i)
        out += struct.pack("<IH", 0, 9) + info + bytes([len(name) // 2]) + name
    return out


def stream(names):
    """Three rows (two values, then NULL where the type has one), the last two values again as an NBCROW."""
    columns = [WIRE[n] for n in names]
    out = colmetadata([c[0] for c in columns])
    for r in (0, 1):
        out += b"\xd1" + b"".join(c[1][r] for c in columns)
    out += b"\xd1" + b"".join(c[2] if c[2] is not None else c[1][0] for c in columns)
    nulls = bytearray((len(columns) + 7) // 8)
    body = b""
    for i, c in enumerate(columns):
        if i % 2 and c[2] is not None:
            nulls[i // 8] |= 1 << (i % 8)
        else:
            body += c[1][1]
    return out + b"\xd2" + bytes(nulls) + body


def write(folder, name, data):
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, name), "wb") as f:
        f.write(data)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--matrix":
        for wire in WIRE:
            for t, target in enumerate(TARGETS):
                write(sys.argv[2], "%s_into_%s" % (wire, target), bytes([1, t]) + stream([wire]))
        return
    corpus = os.path.join(os.path.dirname(os.path.abspath(__file__)), "corpus")
    names = sorted(WIRE)
    write(corpus + "/tds_tokens", "d2_every_width", stream(names))
    for name, info in REFUSED.items():
        write(corpus + "/tds_tokens", "d2_refused_" + name, colmetadata([info]) + b"\xd1\x04\x65\x00\x00\x00")
    # The catalog's types are the wire's own; then pairs that differ in width, in kind, or not at all.
    write(corpus + "/returning_parser", "d1_every_width", b"\x00" + stream(names))
    for wire, target in (("intn8", "integer"), ("intn4", "bigint"), ("intn1", "boolean"), ("intn2", "utinyint"),
                         ("bigint", "smallint"), ("floatn4", "double"), ("floatn8", "decimal18_2"),
                         ("moneyn8", "decimal10_4"), ("moneyn4", "decimal10_4"), ("decimal17_38_0", "decimal18_2"),
                         ("decimal17_38_0", "decimal38_0"), ("decimal9_18_2", "decimal18_2"), ("guid16", "blob"),
                         ("guid16", "uuid"), ("varbinary", "uuid"), ("datetimn8", "timestamp"),
                         ("datetime2_7", "timestamp"), ("date", "timestamp"), ("datetimeoffset_7", "timestamp"),
                         ("nvarchar", "varchar"), ("varchar", "blob"), ("intn8", "varchar"), ("decimal17_38_0", "varchar")):
        write(corpus + "/returning_parser", "d1_%s_into_%s" % (wire, target),
              bytes([1, TARGETS.index(target)]) + stream([wire]))
    # What fuzz_returning_parser found when it was written: the two paths read these streams differently.
    def regression(name, info, rows, target="wire"):
        write(corpus + "/returning_parser", "regression_" + name,
              bytes([1, TARGETS.index(target)]) + colmetadata([info]) + rows)

    regression("varbinary_into_varchar", WIRE["varbinary"][0], b"\xd1\x02\x00\xff\xfe", "varchar")
    regression("all_null_of_no_arm", b"\x62\x49\x1f\x00\x00", b"\xd2\x01", "varchar")  # sql_variant, NULL by the bitmap
    regression("null_of_no_arm_in_row", b"\x62\x49\x1f\x00\x00", b"\xd1\x00\x00\x00\x00\xd2\x01", "varchar")
    regression("null_of_no_arm_present_in_nbcrow", b"\x62\x49\x1f\x00\x00", b"\xd2\x00\x00\x00\x00\x00", "varchar")
    # A CLR type: its largest size, database "", schema sys, type geometry, the assembly's name "".
    clr = b"\xf0\xff\xff\x00\x03" + "sys".encode("utf-16le") + b"\x08" + "geometry".encode("utf-16le") + b"\x00\x00"
    regression("null_clr_of_no_arm_in_row", clr, b"\xd1" + b"\xff" * 8, "varchar")
    regression("guid_prefix_4", WIRE["guid16"][0], b"\xd1\x04" + b"\x01" * 16)
    regression("nbc_length_0", WIRE["decimal9_18_2"][0], b"\xd2\x00\x00")
    regression("datetimeoffset_longer", WIRE["datetimeoffset_0"][0], b"\xd1\x0a" + b"\x01" * 10)
    regression("time_past_a_day", WIRE["time_7"][0], b"\xd1\x05" + b"\xff" * 5)


if __name__ == "__main__":
    main()
