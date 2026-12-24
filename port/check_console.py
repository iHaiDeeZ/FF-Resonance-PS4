"""Compare the most recent PS4 launch with the local check_init.sh transcript."""
import argparse
from pathlib import Path
import re


def lines(path):
    data = path.read_bytes()
    return data.decode("utf-16" if data.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig").splitlines()


def verify(console, local, version):
    start = next((i for i in reversed(range(len(console)))
                  if re.match(r"\d+\.\d+ main entered ", console[i])), None)
    if start is None or console[start] != f"{version} main entered 0x00000000":
        raise ValueError(f"latest launch does not match {version}")
    actual = console[start+1:]
    begin = local.index("main 0x00000000")
    end = next((i for i in range(begin, len(local)) if local[i].startswith("PASS: UE ")), None)
    if end is None or any("FAIL:" in line for line in local[begin:]):
        raise ValueError("missing successful local UE checkpoint")
    expected = local[begin:end] + [local[end] + " 0x00000000"]
    if version in ("01.38","01.39","01.40","01.41","01.42","01.43"):
        expected.extend(f"VideoOut presented slot 0x{slot:08x}" for slot in (0,1,0))
        expected.append("PASS: 3 startup frames shown 0x00000000")
    if version in ("01.44","01.45","01.46"):
        expected.extend(f"VideoOut presented slot 0x{slot:08x}" for slot in (0,1,0,1,0,1))
        expected.append("PASS: 6 startup frames shown 0x00000000")
    if version=="01.37":
        expected.extend(["VideoOut presented slot 0x00000000",
                         "VideoOut presented slot 0x00000001",
                         "PASS: 2 black buffers shown 0x00000000"])
    for i, line in enumerate(expected):
        observed = actual[i] if i < len(actual) else "<end of log>"
        if observed != line:
            raise ValueError(f"PS4 line {start+i+2} expected {line!r}, got {observed!r}")
    if actual[len(expected):][-2:] != ["message dialog terminated 0x00000000",
                                       "requesting shell exit 0x00000000"]:
        raise ValueError("waiting for dialog termination and shell exit request")
    return len(expected)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("version")
    parser.add_argument("console", type=Path)
    parser.add_argument("local", type=Path)
    args = parser.parse_args()
    try:
        count = verify(lines(args.console), lines(args.local), args.version)
    except ValueError as error:
        raise SystemExit(str(error))
    print(f"v{args.version} matched {count} local entries through PASS. Dialog terminated and shell exit requested.")
