#!/usr/bin/env python3
"""Decode a binary frame log (frame_log.qflg) into the FLOG text rows.

A profiling build (debug, or a release built with PS2_QUAKE_PROFILE=1) with
ps2_frame_log 1 writes one binary row per frame to <gamedir>/frame_log.qflg
(src/ps2/debug/frame_log.h has the format): baseq2/frame_log.qflg under PCSX2,
the same folder on a USB stick or the HDD. The EE only copies values; this does
the formatting it used to, and the cycles-to-microseconds conversion with the
rate in the file's header.

The output is the text the other scripts here always read, so they compare a
.qflg against .flog baselines from before the binary log:
  FLOG#hdr,frame,<columns>,logBusy,logFlush    the column names, once
  FLOG,<frame>,<values>                        one row per frame
  FLOG#note,<text>   FLOG#map,<frame>,<name>   FLOG#open,<frame>,<name>
  FLOG#ready,<frame>,<name>   FLOG#seg,<frame>,<label>    FLOG#lost,<frame>,<bytes>
  FLOG#end,<frame>
logBusy is 1 when a frame-log flush was being written as the row was captured,
logFlush when one started since the row before: the log's own writes, to check
a slow row against.

summarize_flog.py, compare_flog.py and frame_budget.py take a .qflg directly
(through summarize_flog.extract); this script writes the decoded text, which is
what to keep as a baseline (-o), and says on stderr what the file lacks: rows
dropped for want of buffer (FLOG#lost), a truncated tail, no End record (a
capture cut short).

Usage: decode_qflg.py <frame_log.qflg> [-o out.flog]
"""
import struct, sys

MAGIC = b'QFLG'
VERSION = 1

REC_COLUMNS, REC_FRAME, REC_NOTE, REC_LOST, REC_END = 1, 2, 3, 4, 5
KIND_CYCLES, KIND_COUNT = 0, 1
NOTE_TEXT, NOTE_MAP, NOTE_OPEN, NOTE_READY, NOTE_OPENS_SKIPPED, NOTE_SEGMENT = 0, 1, 2, 3, 4, 5
NOTE_PREFIX = {NOTE_MAP: 'FLOG#map', NOTE_OPEN: 'FLOG#open', NOTE_READY: 'FLOG#ready',
               NOTE_SEGMENT: 'FLOG#seg'}

ROW_WRITER_BUSY, ROW_FLUSH_STARTED = 1, 2


def is_qflg(path):
    with open(path, 'rb') as f:
        return f.read(4) == MAGIC


def decode(path):
    """Returns (lines, problems): the FLOG text lines, and what is wrong with the file."""
    data = open(path, 'rb').read()
    if len(data) < 32 or data[:4] != MAGIC:
        sys.exit(f"{path}: not a .qflg frame log (no QFLG header)")
    version, header_bytes, per_ms = struct.unpack_from('<HHI', data, 4)
    if version != VERSION:
        sys.exit(f"{path}: .qflg version {version}, this decoder reads {VERSION}")

    lines, problems = [], []
    columns = None   # [(name, kind)]
    row_fmt = None
    lost_total = 0
    end_seen = False
    at = header_bytes

    def us(cycles):
        return (cycles * 1000) // per_ms if per_ms else 0

    while at < len(data):
        if at + 4 > len(data):
            problems.append(f"truncated record header at byte {at}")
            break
        rtype, _, payload = struct.unpack_from('<BBH', data, at)
        body = at + 4
        nxt = at + ((4 + payload + 3) & ~3)
        if body + payload > len(data):
            problems.append(f"truncated record (type {rtype}, {payload} bytes) at byte {at}")
            break

        if rtype == REC_COLUMNS:
            count = struct.unpack_from('<H', data, body)[0]
            cols, p = [], body + 4
            for _ in range(count):
                kind, length = data[p], data[p + 1]
                cols.append((data[p + 2:p + 2 + length].decode('ascii', 'replace'), kind))
                p += 2 + length
            if columns is None:
                columns = cols
                row_fmt = '<II' + ''.join('i' if k == KIND_COUNT else 'I' for _, k in cols)
                lines.append('FLOG#hdr,frame,' + ','.join(n for n, _ in cols) + ',logBusy,logFlush')
                lines.append('FLOG#note,timings are microseconds')
            elif cols != columns:
                sys.exit(f"{path}: the columns change at byte {at}: two builds' captures in one file")

        elif rtype == REC_FRAME:
            if columns is None:
                sys.exit(f"{path}: a row before the columns at byte {at}")
            values = struct.unpack_from(row_fmt, data, body)
            frame, flags = values[0], values[1]
            out = [str(frame)]
            for (_, kind), v in zip(columns, values[2:]):
                out.append(str(v) if kind == KIND_COUNT else str(us(v)))
            out.append('1' if flags & ROW_WRITER_BUSY else '0')
            out.append('1' if flags & ROW_FLUSH_STARTED else '0')
            lines.append('FLOG,' + ','.join(out))

        elif rtype == REC_NOTE:
            frame, kind = struct.unpack_from('<IB', data, body)
            text = data[body + 8:body + payload]
            if kind == NOTE_TEXT:
                lines.append('FLOG#note,' + text.decode('ascii', 'replace'))
            elif kind == NOTE_OPENS_SKIPPED:
                lines.append(f"FLOG#open,{frame},+{struct.unpack_from('<I', text)[0]} more")
            elif kind in NOTE_PREFIX:
                lines.append(f"{NOTE_PREFIX[kind]},{frame},{text.decode('ascii', 'replace')}")
            else:
                problems.append(f"unknown note kind {kind} at byte {at}")

        elif rtype == REC_LOST:
            frame, lost = struct.unpack_from('<II', data, body)
            lost_total += lost
            lines.append(f"FLOG#lost,{frame},{lost}")

        elif rtype == REC_END:
            frame = struct.unpack_from('<I', data, body)[0]
            lines.append(f"FLOG#end,{frame}")
            end_seen = True

        else:
            problems.append(f"unknown record type {rtype} at byte {at}; skipped")
        at = nxt

    if lost_total:
        problems.append(f"{lost_total} bytes of rows and notes dropped (both buffer halves were taken)")
    if not end_seen:
        problems.append("no End record: the capture was cut short")
    return lines, problems


def main():
    args = sys.argv[1:]
    out = None
    if '-o' in args:
        i = args.index('-o')
        out = args[i + 1]
        del args[i:i + 2]
    if len(args) != 1:
        sys.exit(__doc__.rstrip())

    lines, problems = decode(args[0])
    for p in problems:
        print(f"{args[0]}: {p}", file=sys.stderr)
    text = '\n'.join(lines) + '\n'
    if out:
        with open(out, 'w') as f:
            f.write(text)
    else:
        sys.stdout.write(text)


if __name__ == '__main__':
    main()
