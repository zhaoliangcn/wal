import json
import sys
import re

BLOCK = re.compile(
    r"(data[/\\](wal|archive|checkpoints)[/\\])|\.enc$|\.lock$|lock$",
    re.IGNORECASE,
)

try:
    payload = json.load(sys.stdin)
except Exception:
    sys.exit(0)

path = str((payload.get("tool_input") or {}).get("file_path", ""))
if BLOCK.search(path):
    sys.stderr.write(f"BLOCKED: protected path '{path}' (WAL runtime data / archive / checkpoints / key / lock files)\n")
    sys.exit(2)

sys.exit(0)
