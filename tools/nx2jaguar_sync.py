"""Mirror complete shader miss records from a PS4, including rate-limited entries."""
from argparse import ArgumentParser
from ftplib import FTP
from pathlib import Path
import re


def fetch(ftp, root, name, size=None):
    path = root / name
    if path.is_file() and path.stat().st_size and (size is None or path.stat().st_size == size):
        return path
    path.parent.mkdir(parents=True, exist_ok=True)
    temp = path.with_suffix(path.suffix + ".part")
    with temp.open("wb") as out:
        ftp.retrbinary("RETR " + name, out.write)
    if not temp.stat().st_size or (size is not None and temp.stat().st_size != size):
        raise ValueError("Incomplete transfer of " + name)
    temp.replace(path)
    return path


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("host")
    parser.add_argument("title_id", type=str.upper)
    parser.add_argument("output", type=Path)
    parser.add_argument("--port", type=int, default=2121)
    args = parser.parse_args()
    if not re.fullmatch("[A-Z0-9]{9}", args.title_id):
        parser.error("Expected a nine-character PS4 title ID")
    with FTP() as ftp:
        ftp.connect(args.host, args.port, timeout=40)
        ftp.login()
        ftp.cwd("/data/" + args.title_id + "/shader-miss")
        listing = []
        ftp.dir(listing.append)
        codes = set()
        count = 0
        for line in listing:
            fields = line.split()
            if not fields or not re.fullmatch(r"[0-9a-f]{64}\.miss", fields[-1]):
                continue
            entry = fetch(ftp, args.output, fields[-1], int(fields[4]))
            m = re.search(r"^code_hash ([0-9a-f]{64})$", entry.read_text(), re.M)
            if not m:
                raise ValueError("Missing code hash in " + entry.name)
            codes.add(m[1])
            count += 1
        print(count, "records,", len(codes), "shader binaries", flush=True)
        for code in sorted(codes):
            fetch(ftp, args.output, "code/" + code + ".bin")


if __name__ == "__main__":
    main()
