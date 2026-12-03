#!/usr/bin/env python3
"""Spec 098, experiment E2: a TDS 8.0 (strict) login by hand, to see what a server answers.

TLS first, then PRELOGIN and LOGIN7 inside it. No driver: every byte sent is built here, so the answers
are the server's to exactly these bytes.

    e2_probe.py HOST PORT CA_FILE PASSWORD

Prints one line per case. Needs Python's ssl with TLS 1.3 and ALPN; nothing else.
"""
import socket
import ssl
import struct
import sys

ENCRYPT = {0x00: "ENCRYPT_OFF", 0x01: "ENCRYPT_ON", 0x02: "ENCRYPT_NOT_SUP", 0x03: "ENCRYPT_REQ"}


def packet(kind, payload, packet_id=1):
    return struct.pack(">BBHHBB", kind, 0x01, len(payload) + 8, 0, packet_id, 0) + payload


def prelogin(encryption):
    # VERSION (6 bytes) and ENCRYPTION (1 byte), then the terminator.
    options = struct.pack(">BHH", 0x00, 11, 6) + struct.pack(">BHH", 0x01, 17, 1) + b"\xff"
    return packet(0x12, options + bytes([17, 0, 0, 0, 0, 0]) + bytes([encryption]))


def login7(tds_version, user, password, server):
    def u(text):
        return text.encode("utf-16-le")

    scrambled = bytes((((b << 4) & 0xF0) | (b >> 4)) ^ 0xA5 for b in u(password))
    fields = [u("e2probe"), u(user), scrambled, u("spec098-e2"), u(server), b"", u("e2probe"), b"", u("master")]
    offset = 94
    table = b""
    for index, data in enumerate(fields):
        table += struct.pack("<HH", offset, len(data) // 2 if index != 5 else len(data))
        offset += len(data)
    tail = bytes(6) + struct.pack("<HH", offset, 0) * 3 + struct.pack("<I", 0)
    fixed = struct.pack("<IIIII", tds_version, 4096, 7, 1, 0) + bytes([0xE0, 0x03, 0x00, 0x00]) + struct.pack("<iI", 0, 0x0409)
    body = fixed + table + tail + b"".join(fields)
    return packet(0x10, struct.pack("<I", len(body) + 4) + body)


def read_message(conn):
    data = b""
    while True:
        header = b""
        while len(header) < 8:
            chunk = conn.recv(8 - len(header))
            if not chunk:
                raise ConnectionError("closed after %d bytes" % (len(data) + len(header)))
            header += chunk
        length = struct.unpack(">H", header[2:4])[0]
        body = b""
        while len(body) < length - 8:
            chunk = conn.recv(length - 8 - len(body))
            if not chunk:
                raise ConnectionError("closed inside a packet")
            body += chunk
        data += body
        if header[1] & 0x01:
            return header[0], data


def parse_prelogin(data):
    found = {}
    at = 0
    while data[at] != 0xFF:
        option, offset, length = struct.unpack(">BHH", data[at:at + 5])
        found[option] = data[offset:offset + length]
        at += 5
    return found


def parse_login(data):
    notes = []
    at = 0
    while at < len(data):
        token = data[at]
        if token in (0xFD, 0xFE, 0xFF):
            at += 13
        elif token in (0xAD, 0xAA, 0xAB, 0xE3, 0xAE):
            if token == 0xAE:
                notes.append("FEATUREEXTACK")
                break
            length = struct.unpack("<H", data[at + 1:at + 3])[0]
            body = data[at + 3:at + 3 + length]
            if token == 0xAD:
                notes.append("LOGINACK interface=%d tds_version=0x%s" % (body[0], body[1:5].hex()))
            elif token == 0xAA:
                number = struct.unpack("<i", body[0:4])[0]
                size = struct.unpack("<H", body[6:8])[0]
                notes.append("ERROR %d state %d: %s" % (number, body[4], body[8:8 + 2 * size].decode("utf-16-le")))
            at += 3 + length
        else:
            notes.append("token 0x%02x, stopped" % token)
            break
    return "; ".join(notes) if notes else "no LOGINACK and no ERROR"


def connect(host, port, ca_file, alpn, max_version=None):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.load_verify_locations(ca_file)
    if alpn:
        context.set_alpn_protocols(alpn)
    if max_version:
        context.maximum_version = max_version
    raw = socket.create_connection((host, port), timeout=10)
    return context.wrap_socket(raw, server_hostname=host)


def case(label, run):
    try:
        print("%-52s %s" % (label, run()))
    except Exception as error:  # every failure is an answer here
        print("%-52s FAILED: %s: %s" % (label, type(error).__name__, error))


def main():
    host, port, ca_file, password = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]

    def handshake(alpn, max_version=None):
        def run():
            with connect(host, port, ca_file, alpn, max_version) as conn:
                return "%s, %s, ALPN selected: %s" % (conn.version(), conn.cipher()[0], conn.selected_alpn_protocol())
        return run

    case("handshake, ALPN tds/8.0", handshake(["tds/8.0"]))
    case("handshake, no ALPN", handshake(None))
    case("handshake, ALPN http/1.1", handshake(["http/1.1"]))
    case("handshake, ALPN tds/8.0, TLS 1.2 at most", handshake(["tds/8.0"], ssl.TLSVersion.TLSv1_2))

    for sent in (0x00, 0x01, 0x02, 0x03):
        def run(sent=sent):
            with connect(host, port, ca_file, ["tds/8.0"]) as conn:
                conn.sendall(prelogin(sent))
                kind, data = read_message(conn)
                options = parse_prelogin(data)
                answer = options[0x01][0]
                return "answer type 0x%02x, ENCRYPTION 0x%02x %s, server %d.%d.%d" % (
                    kind, answer, ENCRYPT.get(answer, "?"), options[0x00][0], options[0x00][1],
                    struct.unpack(">H", options[0x00][2:4])[0])
        case("PRELOGIN sending %s" % ENCRYPT[sent], run)

    for label, version, alpn, with_prelogin in (
            ("LOGIN7 version 0x08000000", 0x08000000, ["tds/8.0"], True),
            ("LOGIN7 version 0x74000004 (TDS 7.4) inside TLS", 0x74000004, ["tds/8.0"], True),
            ("LOGIN7 version 0x08000000, no ALPN", 0x08000000, None, True),
            ("LOGIN7 version 0x08000000, no PRELOGIN first", 0x08000000, ["tds/8.0"], False)):
        def run(version=version, alpn=alpn, with_prelogin=with_prelogin):
            with connect(host, port, ca_file, alpn) as conn:
                if with_prelogin:
                    conn.sendall(prelogin(0x01))
                    read_message(conn)
                conn.sendall(login7(version, "sa", password, host))
                kind, data = read_message(conn)
                return "answer type 0x%02x, %s" % (kind, parse_login(data))
        case(label, run)


if __name__ == "__main__":
    main()
