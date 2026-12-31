"""Write the standalone Remote client ZIP (for the friend who joins).

Usage:
  python -I package/client-zip.py <staged TwinPort folder> <output.zip>
  python -I package/client-zip.py --client-exe <TwinPortClient.exe> <output.zip>
"""
import argparse
import json
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

here = Path(__file__).resolve().parent / "remote-client"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path, help="staged TwinPort folder, or the client executable with --client-exe")
parser.add_argument("output", type=Path)
parser.add_argument("--client-exe", action="store_true", help="use repository license files with a separately built client")
args = parser.parse_args()

if args.client_exe:
    root = here.parent.parent
    files = {
        "TwinPortClient.exe": args.source,
        "LICENSE.txt": root / "LICENSE",
        "licenses/GPL-3.0.txt": root / "licenses/GPL-3.0.txt",
        "THIRD_PARTY_NOTICES.md": root / "THIRD_PARTY_NOTICES.md",
    }
    licenses = root / "licenses/remote"
else:
    stage = args.source
    version, = json.loads((stage / "versions.json").read_text(encoding="utf-8-sig")).values()  # {runner hash: VODKA version}
    files = {
        "TwinPortClient.exe": stage / "payload" / version / "remote" / "TwinPortClient.exe",
        "LICENSE.txt": stage / "licenses/TwinPort-MIT.txt",
        "licenses/GPL-3.0.txt": stage / "licenses/GPL-3.0.txt",  # for the bundled FFmpeg (GPL-2.0-or-later)
        "THIRD_PARTY_NOTICES.md": stage / "THIRD_PARTY_NOTICES.md",
    }
    licenses = stage / "licenses/remote"
files |= {f"licenses/{p.relative_to(licenses).as_posix()}": p for p in sorted(licenses.rglob("*")) if p.is_file()}
if len(files) <= 20 or any(not p.is_file() for p in files.values()):
    raise SystemExit("Remote client executable or license files are missing.")
with ZipFile(args.output, "x", ZIP_DEFLATED, compresslevel=9) as z:
    # CRLF and a BOM: Notepad and older tools read the accents right.
    text = (here / "README.txt").read_text(encoding="utf-8").replace("\n", "\r\n")
    z.writestr("TwinPortRemoteClient/README.txt", text.encode("utf-8-sig"))
    for name, path in files.items():
        z.write(path, f"TwinPortRemoteClient/{name}")
print(f"{args.output.name}: {len(files) + 1} files, {args.output.stat().st_size / 1048576:.1f} MiB")
