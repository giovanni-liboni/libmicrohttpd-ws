"""Fail unless every Autobahn case passed: OK, NON-STRICT or INFORMATIONAL."""
import json
import sys

ok = {"OK", "NON-STRICT", "INFORMATIONAL"}
with open(sys.argv[1]) as f:
    results = json.load(f)
failed, total = [], 0
for agent, cases in results.items():
    for case, r in cases.items():
        total += 1
        if r["behavior"] not in ok or r["behaviorClose"] not in ok:
            failed.append(f"{agent} {case}: {r['behavior']} / close {r['behaviorClose']}")
for line in sorted(failed):
    print("FAIL", line)
print(f"{total - len(failed)}/{total} cases passed")
sys.exit(1 if failed or total == 0 else 0)
