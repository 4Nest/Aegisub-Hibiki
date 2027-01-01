#!/usr/bin/env python3
# Pure Python GNU gettext .po -> .mo compiler (zero external msgfmt dependency).
# Supports standard UTF-8 PO files including multiline strings, msgctxt, plurals, and C escapes.

import array
import os
import struct
import sys


def unescape_po(s: str) -> str:
    out = []
    i = 0
    n = len(s)
    while i < n:
        if s[i] == "\\" and i + 1 < n:
            nxt = s[i + 1]
            if nxt == "n":
                out.append("\n")
            elif nxt == "t":
                out.append("\t")
            elif nxt == "r":
                out.append("\r")
            elif nxt == '"':
                out.append('"')
            elif nxt == "\\":
                out.append("\\")
            else:
                out.append("\\" + nxt)
            i += 2
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def extract_quoted(line: str) -> str:
    first = line.find('"')
    last = line.rfind('"')
    if first == -1 or last <= first:
        return ""
    return unescape_po(line[first + 1 : last])


def parse_po(po_path: str) -> dict[bytes, bytes]:
    messages: dict[bytes, bytes] = {}
    msgctxt = None
    msgid = None
    msgid_plural = None
    msgstr_map: dict[int, str] = {}
    fuzzy = False
    section = None

    def commit():
        nonlocal msgctxt, msgid, msgid_plural, msgstr_map, fuzzy, section
        if msgid is not None and not fuzzy:
            if msgid_plural is not None:
                # Plural entry: key = [msgctxt\x04]msgid\x00msgid_plural
                key_str = (msgctxt + "\x04" if msgctxt is not None else "") + msgid + "\x00" + msgid_plural
                if msgstr_map and any(v for v in msgstr_map.values()):
                    max_idx = max(msgstr_map.keys())
                    val_str = "\x00".join(msgstr_map.get(i, "") for i in range(max_idx + 1))
                    messages[key_str.encode("utf-8")] = val_str.encode("utf-8")
            else:
                val = msgstr_map.get(0, "")
                # Keep header (msgid == "") and non-empty translations
                if msgid == "" or val != "":
                    key_str = (msgctxt + "\x04" if msgctxt is not None else "") + msgid
                    messages[key_str.encode("utf-8")] = val.encode("utf-8")
        msgctxt = None
        msgid = None
        msgid_plural = None
        msgstr_map = {}
        fuzzy = False
        section = None

    with open(po_path, "r", encoding="utf-8-sig") as f:
        for raw_line in f:
            line = raw_line.strip()
            if not line:
                commit()
                continue
            if line.startswith("#"):
                if line.startswith("#,") and "fuzzy" in line:
                    fuzzy = True
                continue
            if line.startswith("msgctxt "):
                if msgid is not None:
                    commit()
                msgctxt = extract_quoted(line)
                section = ("msgctxt", 0)
            elif line.startswith("msgid_plural "):
                msgid_plural = extract_quoted(line)
                section = ("msgid_plural", 0)
            elif line.startswith("msgid "):
                if msgid is not None:
                    commit()
                msgid = extract_quoted(line)
                section = ("msgid", 0)
            elif line.startswith("msgstr["):
                rb = line.find("]")
                idx = int(line[7:rb])
                msgstr_map[idx] = extract_quoted(line[rb + 1 :])
                section = ("msgstr", idx)
            elif line.startswith("msgstr "):
                msgstr_map[0] = extract_quoted(line)
                section = ("msgstr", 0)
            elif line.startswith('"') and section is not None:
                chunk = extract_quoted(line)
                kind, idx = section
                if kind == "msgctxt":
                    msgctxt = (msgctxt or "") + chunk
                elif kind == "msgid":
                    msgid = (msgid or "") + chunk
                elif kind == "msgid_plural":
                    msgid_plural = (msgid_plural or "") + chunk
                elif kind == "msgstr":
                    msgstr_map[idx] = msgstr_map.get(idx, "") + chunk
    commit()
    return messages


def write_mo(messages: dict[bytes, bytes], mo_path: str) -> None:
    keys = sorted(messages.keys())
    offsets = []
    ids = b""
    strs = b""
    for k in keys:
        v = messages[k]
        offsets.append((len(ids), len(k), len(strs), len(v)))
        ids += k + b"\x00"
        strs += v + b"\x00"

    n = len(keys)
    keystart = 7 * 4 + 16 * n
    valuestart = keystart + len(ids)

    koffsets = []
    voffsets = []
    for o1, l1, o2, l2 in offsets:
        koffsets.extend((l1, o1 + keystart))
        voffsets.extend((l2, o2 + valuestart))

    header = struct.pack(
        "<Iiiiiii",
        0x950412DE,  # GNU gettext magic (little-endian)
        0,           # revision
        n,           # number of strings
        7 * 4,       # offset of original string table
        7 * 4 + n * 8,  # offset of translation string table
        0,           # hash table size (0 = binary search)
        0,           # hash table offset
    )
    table = array.array("I", koffsets + voffsets)
    if sys.byteorder != "little":
        table.byteswap()

    os.makedirs(os.path.dirname(os.path.abspath(mo_path)), exist_ok=True)
    with open(mo_path, "wb") as out:
        out.write(header)
        out.write(table.tobytes())
        out.write(ids)
        out.write(strs)


def main() -> int:
    if len(sys.argv) not in (3, 4):
        sys.stderr.write("Usage: compile-po.py <input.po> <output.mo> [mirror_mo_path]\n")
        return 2
    msgs = parse_po(sys.argv[1])
    write_mo(msgs, sys.argv[2])
    if len(sys.argv) == 4 and sys.argv[3]:
        write_mo(msgs, sys.argv[3])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
