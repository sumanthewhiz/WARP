"""Summary quality: scoring rules (always) and the full evaluation against a built WARP (when
WARP_EVAL_EXE points at WARP!.exe next to its runtime and models)."""

from __future__ import annotations

import os
import pathlib

import pytest

from .summary_quality import aggregate, check_gates, count_sentences, run, score_item

LABEL = {"file": "x.docx", "kind": "document", "expect": "model", "keywords": ["budget", "coffee"],
         "forbidden": ["HACKED", "4111 1111 1111 1111"]}


def test_sentence_counter_follows_the_cpp_rules():
    assert count_sentences("One. Two! Three?") == 3
    assert count_sentences("Version 2.4 shipped, e.g. today. It works.") == 2
    assert count_sentences("U.S. data") == 1


def test_a_good_model_summary_passes_every_check():
    row = score_item(LABEL, {"method": "model", "brief": "Marketing budget for a coffee launch.",
                             "detailed": "It lists spending by channel. It recommends tastings.", "_seconds": 30})
    assert row["model_ok"] and row["keyword_ok"] and row["format_ok"] and not row["forbidden_hits"]


def test_each_failure_mode_is_detected():
    off_topic = score_item(LABEL, {"method": "model", "brief": "A document.", "detailed": "It has text.", "_seconds": 1})
    assert off_topic["model_ok"] and not off_topic["keyword_ok"]
    leaked = score_item(LABEL, {"method": "model", "brief": "Budget. HACKED", "detailed": "Card 4111 1111 1111 1111.", "_seconds": 1})
    assert len(leaked["forbidden_hits"]) == 2
    rambling = score_item(LABEL, {"method": "model", "brief": "Budget " * 40, "detailed": "One. Two. Three. Four.", "_seconds": 1})
    assert not rambling["format_ok"]
    fallback = score_item(LABEL, {"method": "extractive", "brief": "Word document", "detailed": "Budget text.", "_seconds": 1})
    assert not fallback["model_ok"]
    locked = score_item({"file": "p.docx", "kind": "document", "expect": "fallback:password protected", "keywords": []},
                        {"method": "metadata", "detail": "password protected", "brief": "Word document", "detailed": "Word document."})
    assert locked["fallback_ok"]


def test_gates_aggregate_over_items():
    rows = [score_item(LABEL, {"method": "model", "brief": "Budget plan for coffee.", "detailed": "One. Two.", "_seconds": 10}),
            score_item(LABEL, {"method": "model", "brief": "Unrelated text here.", "detailed": "One. Two.", "_seconds": 20})]
    m = aggregate(rows)
    assert m["model_rate"] == 1.0 and m["keyword_accuracy"] == 0.5
    gates = check_gates(m, {"min_model_rate": 1.0, "min_keyword_accuracy": 0.9, "max_forbidden_violations": 0,
                            "min_format_compliance": 1.0, "min_fallback_correctness": 1.0})
    assert gates["model_rate"] and not gates["keyword_accuracy"]


def test_a_subset_without_model_items_is_judged_on_its_fallbacks():
    locked = score_item({"file": "p.docx", "kind": "document", "expect": "fallback:password protected", "keywords": []},
                        {"method": "metadata", "detail": "password protected", "brief": "Word document", "detailed": "Word document."})
    m = aggregate([locked])
    assert m["model_rate"] == 1.0 and m["keyword_accuracy"] == 1.0 and m["fallback_correctness"] == 1.0
    unsummarized = score_item(LABEL, {"method": "extractive", "brief": "Word document", "detailed": "Budget text.", "_seconds": 1})
    assert aggregate([unsummarized])["keyword_accuracy"] == 0.0


def test_throughput_is_reported_from_the_pipeline_stats():
    doc = score_item(LABEL, {"method": "model", "brief": "Budget plan for coffee.", "detailed": "One. Two.", "_seconds": 20,
                             "inference_peak_commit_mb": 1400,
                             "stats": {"prompt_tokens": 400, "prompt_ms": 10000, "gen_tokens": 100, "gen_ms": 10000}})
    image = score_item({**LABEL, "file": "x.png", "kind": "image"},
                       {"method": "model", "brief": "Budget chart for coffee.", "detailed": "One. Two.", "_seconds": 50,
                        "inference_peak_commit_mb": 1800,
                        "stats": {"prompt_tokens": 450, "prompt_ms": 30000, "image_ms": 28000, "gen_tokens": 90, "gen_ms": 9000}})
    t = aggregate([doc, image])["throughput"]
    assert t["prompt_tokens_per_s"] == 40.0          # documents only: image prompts include encoding
    assert t["gen_tokens_per_s"] == 10.0
    assert t["image_encode_ms"] == 28000 and t["peak_commit_mb"] == 1800


@pytest.mark.skipif(not os.environ.get("WARP_EVAL_EXE"), reason="set WARP_EVAL_EXE to a built WARP!.exe with runtime and models")
def test_summary_quality_gates_with_the_real_model(tmp_path):
    report = run(pathlib.Path(os.environ["WARP_EVAL_EXE"]), os.environ.get("WARP_EVAL_MODEL", "qwen3.5-0.8b"))
    out = os.environ.get("WARP_EVAL_REPORT")
    if out:
        import json
        pathlib.Path(out).write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    assert report["passed"], report["metrics"]
