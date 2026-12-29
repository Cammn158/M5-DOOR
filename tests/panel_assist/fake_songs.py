"""Stands in for nuc_hub/music_worker.py: "songs" whose every sample says where it is, so that a test can tell exactly
what was heard. "<name> <seconds>" is a song of that length; "không có" is not found."""
import array
import json
import sys

request = json.loads(sys.stdin.buffer.readline())
query = request.get("query") or f"liên quan {len(request['played'])} 2"
seconds = query.rpartition(" ")[2]
if not seconds.isdigit():
    sys.exit("nothing found")
seconds = int(seconds)
sys.stderr.buffer.write(f"TITLE id{abs(hash(query)) % 10**8} {seconds} {query}\n".encode())
sys.stderr.flush()
# Counts 1..20000 again and again: the position modulo 1.25 s
sys.stdout.buffer.write(array.array("h", [i % 20000 + 1 for i in range(seconds * 16000)]).tobytes())
