#!/usr/bin/env python3
"""CI gate for retrieval-first Z3 and TLA+ proofs.

A changed proof file must have a machine-readable evidence record under
formal/proofgate/.  Each record names the files it covers, the rag9p queries
run against `proof_textbooks` and `z3_tla_docs`, the hits used, and the
configs/files that were verified.  The gate then replays formal/run.sh and
requires a PASS.

Usage:

    python3 formal/check_gate.py                 # changes against origin/main
    python3 formal/check_gate.py --base HEAD~1
    python3 formal/check_gate.py --all           # audit every tracked spec
    python3 formal/check_gate.py --no-run        # evidence only
    python3 formal/check_gate.py --rag           # also resolve hits in rag9p

The exit status is 0 only when every changed proof file has fresh evidence
with at least three queries and at least one hit (or an explicit `none`
record), and formal/run.sh passes.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any

EVIDENCE_DIR = "formal/proofgate"
BASELINE = "formal/proofgate-baseline.json"
RUNNER = "formal/run.sh"
HIT_RE = re.compile(r"\(Part (\d+)\)\s*$")
CATEGORIES = {"proof_textbooks", "z3_tla_docs"}
EXCLUDED_PREFIXES = ("formal/tla/states/",)


def fail(message: str) -> None:
    print(f"proofgate: FAIL: {message}")
    raise SystemExit(1)


def git(root: Path, *args: str, check: bool = False) -> subprocess.CompletedProcess:
    return subprocess.run(["git", *args], cwd=root, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=check)


def repo_root() -> Path:
    p = git(Path.cwd(), "rev-parse", "--show-toplevel")
    if p.returncode != 0:
        fail("not inside a git repository")
    return Path(p.stdout.strip())


def default_base(root: Path) -> str:
    for ref in ("origin/main", "origin/master", "refs/remotes/origin/HEAD"):
        if git(root, "rev-parse", "--verify", ref).returncode == 0:
            return ref
    return "HEAD~1"


def diff_names(root: Path, base: str, worktree: bool) -> set[str]:
    names: set[str] = set()
    specs = [f"{base}...HEAD", f"{base}..HEAD"]
    for spec in specs:
        p = git(root, "diff", "--name-only", "--diff-filter=ACMR", spec)
        if p.returncode == 0:
            names.update(line.strip() for line in p.stdout.splitlines() if line.strip())
            break
    if worktree:
        for args in (("diff", "--name-only", "--diff-filter=ACMR"),
                     ("diff", "--cached", "--name-only", "--diff-filter=ACMR"),
                     ("ls-files", "--others", "--exclude-standard")):
            p = git(root, *args)
            if p.returncode == 0:
                names.update(line.strip() for line in p.stdout.splitlines() if line.strip())
    return names


def all_proof_files(root: Path) -> set[str]:
    names: set[str] = set()
    for args in (("ls-files", "formal/tla", "formal/z3"),
                 ("ls-files", "--others", "--exclude-standard", "formal/tla", "formal/z3")):
        p = git(root, *args)
        if p.returncode == 0:
            names.update(line.strip() for line in p.stdout.splitlines() if line.strip())
    return names


def is_proof(path: str) -> bool:
    if any(path.startswith(prefix) for prefix in EXCLUDED_PREFIXES):
        return False
    if path.startswith("formal/z3/") and path.endswith(".smt2"):
        return True
    if path.startswith("formal/tla/") and path.endswith((".tla", ".cfg")):
        return True
    return False


def load_json(path: Path, what: str) -> Any:
    try:
        return json.loads(path.read_text())
    except FileNotFoundError:
        fail(f"missing {what}: {path}")
    except json.JSONDecodeError as exc:
        fail(f"{what} is not valid JSON ({path}): {exc}")


def validate_record(record: Any, source: str) -> dict[str, Any]:
    if not isinstance(record, dict):
        fail(f"{source}: a record must be a JSON object")
    files = record.get("files")
    if not isinstance(files, list) or not files or not all(isinstance(f, str) and f for f in files):
        fail(f"{source}: 'files' must be a non-empty list of paths")
    queries = record.get("queries")
    if not isinstance(queries, list) or len(queries) < 3:
        fail(f"{source}: 'queries' must list at least three queries")
    seen: set[tuple[str, str]] = set()
    for q in queries:
        if not isinstance(q, dict) or q.get("category") not in CATEGORIES:
            fail(f"{source}: every query needs category proof_textbooks or z3_tla_docs")
        text = q.get("q")
        if not isinstance(text, str) or len(text.strip()) < 3:
            fail(f"{source}: every query needs a non-empty 'q'")
        seen.add((q["category"], text.strip().lower()))
    if len(seen) < 3:
        fail(f"{source}: fewer than three distinct queries")
    hits = record.get("hits")
    if not isinstance(hits, list) or not hits:
        fail(f"{source}: 'hits' must name at least one hit or an explicit none")
    for hit in hits:
        if not isinstance(hit, dict):
            fail(f"{source}: every hit must be an object")
        if "none" in hit:
            if not isinstance(hit["none"], str) or len(hit["none"].strip()) < 3:
                fail(f"{source}: a none hit needs a reason")
            continue
        if hit.get("category") not in CATEGORIES:
            fail(f"{source}: hit category must be proof_textbooks or z3_tla_docs")
        if not isinstance(hit.get("title"), str) or not hit["title"].strip():
            fail(f"{source}: hit needs a title")
        if not isinstance(hit.get("part"), int) or hit["part"] <= 0:
            fail(f"{source}: hit needs a positive integer part")
    verified = record.get("verified")
    if not isinstance(verified, list) or not verified or not all(isinstance(v, str) and v for v in verified):
        fail(f"{source}: 'verified' must list at least one config or file")
    return record


def load_records(root: Path) -> list[dict[str, Any]]:
    directory = root / EVIDENCE_DIR
    if not directory.is_dir():
        return []
    records: list[dict[str, Any]] = []
    for path in sorted(directory.glob("*.json")):
        data = load_json(path, "evidence record")
        items = data if isinstance(data, list) else [data]
        for item in items:
            item = validate_record(item, str(path.relative_to(root)))
            item["_source"] = str(path.relative_to(root))
            records.append(item)
    return records


def load_baseline(root: Path) -> dict[str, str]:
    path = root / BASELINE
    if not path.exists():
        return {}
    data = load_json(path, "baseline")
    exempt = data.get("exempt", {}) if isinstance(data, dict) else {}
    if isinstance(exempt, list):
        # Legacy list form carries no blob, so it cannot grandfather an edit.
        return {item: "" for item in exempt if isinstance(item, str)}
    if not isinstance(exempt, dict):
        fail(f"{path}: 'exempt' must map paths to blob hashes")
    return {str(key): str(value) for key, value in exempt.items()}


def blob_sha(root: Path, path: str) -> str:
    p = git(root, "hash-object", path)
    return p.stdout.strip() if p.returncode == 0 else ""


def is_grandfathered(root: Path, path: str, baseline: dict[str, str]) -> bool:
    expected = baseline.get(path)
    return bool(expected) and blob_sha(root, path) == expected


def check_evidence(records: list[dict[str, Any]], path: str) -> tuple[bool, str]:
    covering = [r for r in records if path in r["files"]]
    if not covering:
        return False, "no evidence record names this file"
    queries: set[tuple[str, str]] = set()
    hits = 0
    real_hits = 0
    for record in covering:
        for q in record["queries"]:
            queries.add((q["category"], q["q"].strip().lower()))
        for hit in record["hits"]:
            hits += 1
            if "none" not in hit:
                real_hits += 1
    if len(queries) < 3:
        return False, f"only {len(queries)} distinct queries"
    if hits < 1:
        return False, "no hit or none record"
    sources = ", ".join(sorted({r["_source"] for r in covering}))
    return True, f"{len(queries)} queries, {hits} hits ({real_hits} resolved) from {sources}"


def run_formal(root: Path, timeout: float) -> bool:
    try:
        p = subprocess.run(["sh", RUNNER], cwd=root, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=timeout)
    except subprocess.TimeoutExpired:
        print(f"verification: {RUNNER} timed out after {timeout:.0f}s")
        return False
    out = p.stdout or ""
    lines = [line.strip() for line in out.splitlines() if line.strip()]
    if p.returncode != 0 or not lines or lines[-1] != "PASS":
        print(f"verification: {RUNNER} FAILED (exit {p.returncode})")
        for line in lines[-30:]:
            print(f"  {line}")
        return False
    print(f"verification: {RUNNER} PASS")
    return True


def rag_lookup(endpoint: str, index: str, hit: dict[str, Any]) -> bool:
    title = hit["title"]
    part = hit["part"]
    body = json.dumps({
        "size": 5,
        "query": {"bool": {"must": [
            {"match_phrase": {"title": title}},
            {"match_phrase": {"title": f"Part {part}"}},
        ]}},
    }).encode()
    url = f"{endpoint.rstrip('/')}/{index}/_search"
    request = urllib.request.Request(url, data=body, headers={
        "Content-Type": "application/json",
        # This cluster stalls gzip responses to urllib3 and friends.
        "Accept-Encoding": "identity",
    })
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            data = json.load(response)
    except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as exc:
        print(f"rag: lookup failed for {title!r}: {exc}")
        return False
    for found in data.get("hits", {}).get("hits", []):
        found_title = found.get("_source", {}).get("title", "")
        if title.lower() in found_title.lower() and HIT_RE.search(found_title):
            if int(HIT_RE.search(found_title).group(1)) == part:
                return True
    return False


def main() -> int:
    ap = argparse.ArgumentParser(description="Retrieval and verification gate for Z3/TLA+ proofs.")
    ap.add_argument("--base", help="git revision to compare against (default: origin/main, origin/master, HEAD~1)")
    ap.add_argument("--all", action="store_true", help="audit every tracked proof file")
    ap.add_argument("--no-worktree", action="store_true", help="ignore uncommitted changes")
    ap.add_argument("--no-run", action="store_true", help="check evidence only")
    ap.add_argument("--rag", action="store_true", help="resolve every cited hit in rag9p")
    ap.add_argument("--rag-url", default="http://192.168.2.113:9200")
    ap.add_argument("--rag-index", default="programming_docs")
    ap.add_argument("--timeout", type=float, default=1800.0)
    args = ap.parse_args()

    root = repo_root()
    records = load_records(root)
    baseline = load_baseline(root)

    base = args.base or default_base(root)
    if args.all:
        changed = {p for p in all_proof_files(root) if is_proof(p)}
        changed_names: set[str] = set()
        print(f"proofgate: all specs ({len(changed)} proof files)")
    else:
        names = diff_names(root, base, not args.no_worktree)
        changed = {p for p in names if is_proof(p)}
        changed_names = names
        print(f"proofgate: base {base} ({len(changed)} changed proof files)")

    if not changed:
        print("proofgate: no changed proof files")
        if args.no_run:
            print("proofgate: PASS (evidence only)")
            return 0
        return 0 if run_formal(root, args.timeout) else 1

    failed = 0
    need_evidence: list[str] = []
    for path in sorted(changed):
        if not any(path in r["files"] for r in records) and is_grandfathered(root, path, baseline):
            print(f"{path}: exempt (unchanged since the gate baseline)")
            continue
        need_evidence.append(path)
        ok, detail = check_evidence(records, path)
        print(f"{path}: {'ok' if ok else 'FAIL'} ({detail})")
        if not ok:
            failed += 1

    if not args.all and need_evidence:
        fresh = [name for name in changed_names
                 if name.startswith(EVIDENCE_DIR + "/") and name.endswith(".json")]
        if not fresh:
            print(f"proofgate: FAIL: proof files changed but no new evidence under {EVIDENCE_DIR}/")
            failed += 1

    if args.rag:
        cited: dict[tuple[str, int], dict[str, Any]] = {}
        for path in need_evidence:
            for record in records:
                if path not in record["files"]:
                    continue
                for hit in record["hits"]:
                    if "none" not in hit:
                        cited[(hit["title"], hit["part"])] = hit
        for hit in cited.values():
            if not rag_lookup(args.rag_url, args.rag_index, hit):
                print(f"rag: FAIL: {hit['title']!r} Part {hit['part']} not found")
                failed += 1

    if failed:
        print(f"proofgate: FAIL ({failed})")
        return 1

    if args.no_run:
        print("proofgate: PASS (evidence only)")
        return 0
    if not run_formal(root, args.timeout):
        print("proofgate: FAIL (verification)")
        return 1
    print("proofgate: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
