"""Validates data/app_catalog.json with the same rules WARP's AppCatalog::CheckEntry enforces.

Usage: python scripts/validate_app_catalog.py [path]   (exit code 0 = valid)
"""
import json
import re
import sys
from pathlib import Path

CATEGORIES = {
    "browser", "communication", "email", "meetings", "productivity", "office", "notes", "task-management",
    "development", "terminal", "database", "design", "photo", "video", "audio", "media", "gaming", "utility",
    "file-management", "system", "security", "cloud-storage", "remote-access", "virtualization", "networking",
    "reading", "ai", "science", "engineering", "finance", "education", "maps", "social",
}
ROLES = {"app", "content", "browser", "system"}


def is_sentence_end(s: str, i: int) -> bool:
    """Mirror of SummaryPrompts::IsSentenceEnd (C++)."""
    c = s[i]
    if c in "\u3002\uff01\uff1f":
        return True
    if c not in ".!?":
        return False
    if i + 1 < len(s) and not s[i + 1].isspace() and s[i + 1] not in "\")":
        return False
    if c == "." and i >= 1 and s[i - 1].isalpha() and (i < 2 or not s[i - 2].isalpha()):
        return False
    return True


def count_sentences(text: str) -> int:
    s = " ".join(text.split())
    n = 0
    content = False
    for i, ch in enumerate(s):
        if ch.isalnum() or ord(ch) > 0x2E80:
            content = True
        if is_sentence_end(s, i) and content:
            n += 1
            content = False
    return n + (1 if content else 0)


def lower_token(s: str, extra: str) -> bool:
    return bool(s) and all(("a" <= c <= "z") or ("0" <= c <= "9") or c in extra or ord(c) >= 0x80 for c in s)


def check_entry(e: dict) -> list:
    p = []
    eid = e.get("id") or "(no id)"

    def bad(msg):
        p.append(f"{eid}: {msg}")

    if not (2 <= len(e.get("id", "")) <= 64 and lower_token(e.get("id", ""), "-")):
        bad("id must be 2-64 chars of a-z, 0-9 and '-'")
    if not (2 <= len(e.get("name", "")) <= 80):
        bad("name must be 2-80 characters")
    if not (1 <= len(e.get("publisher", "")) <= 80):
        bad("publisher must be 1-80 characters")
    if e.get("category") not in CATEGORIES:
        bad(f"unknown category '{e.get('category')}'")
    if e.get("role") not in ROLES:
        bad("role must be app, content, browser or system")
    exes = [x.lower() for x in e.get("exe", [])]
    aumids = [a.lower() for a in e.get("aumid", [])]
    if not exes and not aumids:
        bad("needs at least one exe or aumid")
    for x in exes:
        # Lowercase file name; single inner spaces are allowed ("adobe premiere pro.exe").
        if not (5 <= len(x) <= 64 and x.endswith(".exe") and not re.search(r"[\\/]|^ | \.exe$|  ", x)
                and lower_token(x, ".-_+() ")):
            bad(f"bad exe '{x}' (lowercase file name ending in .exe)")
    for a in aumids:
        if not (1 <= len(a) <= 128 and lower_token(a, ".-_!")):
            bad(f"bad aumid '{a}' (lowercase AUMID or package family name)")
    brief, detailed = e.get("brief", ""), e.get("detailed", "")
    if not (20 <= len(brief) <= 140) or "\n" in brief:
        bad("brief must be one line of 20-140 characters")
    words = len(brief.split())
    if not (4 <= words <= 22):
        bad("brief must have 4-22 words")
    if not (80 <= len(detailed) <= 480) or "\n" in detailed:
        bad("detailed must be 80-480 characters on one line")
    sentences = count_sentences(detailed)
    if not (2 <= sentences <= 3):
        bad(f"detailed must be 2 or 3 sentences (found {sentences})")
    return p


def validate(doc: dict) -> list:
    problems = []
    if not isinstance(doc, dict):
        return ["catalog is not a JSON object"]
    if not isinstance(doc.get("version"), int) or doc["version"] < 1:
        problems.append("catalog version must be >= 1")
    apps = doc.get("apps")
    if not isinstance(apps, list) or not apps:
        return problems + ["catalog has no apps array"]
    ids, exes, aumids = set(), {}, {}
    for e in apps:
        problems += check_entry(e)
        if e.get("id") in ids:
            problems.append(f"{e.get('id')}: duplicate id")
        ids.add(e.get("id"))
        for x in e.get("exe", []):
            if x.lower() in exes:
                problems.append(f"{e.get('id')}: exe '{x}' already belongs to {exes[x.lower()]}")
            exes[x.lower()] = e.get("id")
        for a in e.get("aumid", []):
            if a.lower() in aumids:
                problems.append(f"{e.get('id')}: aumid '{a}' already belongs to {aumids[a.lower()]}")
            aumids[a.lower()] = e.get("id")
    return problems


def main() -> int:
    path = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "data" / "app_catalog.json"
    doc = json.loads(path.read_text(encoding="utf-8"))
    problems = validate(doc)
    for p in problems:
        print(p)
    roles = {}
    for e in doc.get("apps", []):
        roles[e.get("role")] = roles.get(e.get("role"), 0) + 1
    print(f"{len(doc.get('apps', []))} entries, roles {roles}, {len(problems)} problem(s)")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
