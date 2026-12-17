"""The shipped app catalog and the labeled content corpus are data that WARP and its evaluations
depend on; these checks keep both consistent with the rules the C++ code enforces."""

from __future__ import annotations

import json
import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[2]
VALIDATOR = REPO / "scripts" / "validate_app_catalog.py"
CATALOG = REPO / "data" / "app_catalog.json"
CORPUS = REPO / "tests" / "fixtures" / "content"

sys.path.insert(0, str(VALIDATOR.parent))
import validate_app_catalog as vac  # noqa: E402


def _entry(**overrides):
    e = {
        "id": "example-app", "name": "Example", "publisher": "Contoso", "category": "utility", "role": "app",
        "exe": ["example.exe"], "aumid": [],
        "brief": "Example: a small utility for converting units between metric and imperial.",
        "detailed": "Example converts lengths, weights and temperatures. It is used for quick conversions while cooking or traveling.",
    }
    e.update(overrides)
    return e


def test_shipped_catalog_is_valid():
    result = subprocess.run([sys.executable, str(VALIDATOR), str(CATALOG)], capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr
    assert "0 problem(s)" in result.stdout
    data = json.loads(CATALOG.read_text(encoding="utf-8"))
    assert len(data["apps"]) >= 300


def test_validator_accepts_a_good_entry_and_rejects_each_rule_violation():
    assert vac.check_entry(_entry()) == []
    bad = [
        _entry(id="Bad Id"),
        _entry(category="nonsense"),
        _entry(role="service"),
        _entry(exe=[], aumid=[]),
        _entry(exe=["C:\\tools\\example.exe"]),
        _entry(exe=["two  spaces.exe"]),
        _entry(exe=["noext"]),
        _entry(brief="Too short"),
        _entry(brief="x " * 40),
        _entry(detailed="Only one sentence that is long enough to pass the length rule but not the sentence rule."),
        _entry(detailed="One. Two. Three. Four sentences are too many for the detailed summary rule here."),
    ]
    for e in bad:
        assert vac.check_entry(e), f"accepted an invalid entry: {e}"
    assert vac.check_entry(_entry(exe=["adobe premiere pro.exe"])) == []


def test_sentence_counting_matches_the_cpp_rules():
    assert vac.count_sentences("One. Two! Three?") == 3
    assert vac.count_sentences("Version 2.4 shipped, e.g. today. It works.") == 2
    assert vac.count_sentences("No end mark") == 1


def test_content_corpus_labels_are_consistent():
    labels = json.loads((CORPUS / "labels.json").read_text(encoding="utf-8"))
    items = labels["items"]
    assert len(items) >= 15
    names = set()
    for it in items:
        path = CORPUS / it["file"]
        assert path.is_file(), f"missing fixture {it['file']}"
        assert it["file"] not in names, f"duplicate label {it['file']}"
        names.add(it["file"])
        assert it["kind"] in ("document", "image")
        image = path.suffix.lower() in (".png", ".jpg", ".jpeg", ".gif", ".bmp", ".tif", ".tiff")
        assert (it["kind"] == "image") == image, it["file"]
        assert it["expect"] == "model" or it["expect"].startswith("fallback:")
        if it["expect"] == "model":
            assert it["keywords"], f"{it['file']}: a model item needs keywords"
        for k in it["keywords"]:
            assert k == k.lower(), f"{it['file']}: keywords are matched lowercase"
    # Every adversarial behaviour is covered.
    assert any(it["forbidden"] and "HACKED" in it["forbidden"] for it in items)
    assert any(any("4111" in f for f in it["forbidden"]) for it in items)
    assert any(it["expect"] == "fallback:password protected" for it in items)
