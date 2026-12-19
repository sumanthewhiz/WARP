"""Live API integration test against a running WARP 7 (API v3).

Runs only when WARP_LIVE_API=1: CI's integration step starts ``WARP!.exe --headless --data-dir
<tmp>`` and sets WARP_LIVE_API=1 and WARP_PID. Locally:

    $env:WARP_LIVE_API = "1"; python -m pytest tests/python/test_live_api.py -m live -v

Checks the pipe from the runner and from an admin-filtered, medium-integrity token (the access a
normal app has), the single-processor limit, the API v3 contract, that a document registered as
recently opened gets a summary that records the file's last-write time, and that a password-protected
(encrypted) document registered the same way leaves no trace. WARP_LIVE_REQUIRE_MODEL=1 additionally
requires the document's summary to be written by the model (CI's model job).
"""

from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import os
import pathlib
import subprocess
import time
import uuid

import pytest

pytestmark = [pytest.mark.live]

if os.environ.get("WARP_LIVE_API") != "1":
    pytest.skip("needs a running WARP instance (set WARP_LIVE_API=1)", allow_module_level=True)

import warp_pipe  # noqa: E402  (tests/python is on sys.path via conftest)

REQUIRE_MODEL = os.environ.get("WARP_LIVE_REQUIRE_MODEL") == "1"


@pytest.fixture(scope="module")
def pipe_ready():
    assert warp_pipe.wait_for_pipe(timeout_s=90), "WARP's session pipe never appeared"
    deadline = time.monotonic() + 90
    last = None
    while time.monotonic() < deadline:
        try:
            last = warp_pipe.call({"op": "GetStatus"})
            if last.get("ok") and last.get("store", {}).get("open"):
                return last
        except OSError as e:  # still starting
            last = e
        time.sleep(1)
    pytest.fail(f"WARP did not become ready: {last!r}")


def _single_bit(mask: int) -> bool:
    return mask != 0 and (mask & (mask - 1)) == 0


def test_ping_and_server_identity(pipe_ready):
    pids: list[int] = []
    r = warp_pipe.call({"op": "Ping"}, server_pid_out=pids)
    assert r["ok"] and r["pong"] and r["api_version"] == 3
    expected = os.environ.get("WARP_PID")
    if expected:
        assert pids and pids[0] == int(expected), f"pipe served by pid {pids} instead of WARP ({expected})"


def test_standard_user_client_can_connect(pipe_ready):
    """A non-elevated, medium-integrity app must be able to open the pipe read/write."""
    r = warp_pipe.call({"op": "Ping"}, as_standard_user=True)
    assert r["ok"] and r["pong"]


def test_status_reports_store_cpu_limit_and_summaries(pipe_ready):
    s = warp_pipe.call({"op": "GetStatus"})
    print(s)
    assert s["store"]["schema_version"] == 7
    assert s["store"]["write_errors"] == 0
    assert isinstance(s["store"]["withheld"], int)
    cpu = s["cpu"]
    assert cpu["limited"], cpu
    assert _single_bit(int(cpu["affinity_mask"], 16)), cpu
    assert isinstance(cpu["balancing"], bool) and isinstance(cpu["moves"], int), cpu
    summaries = s["summaries"]
    assert summaries["enabled"]
    assert summaries["running"]
    assert summaries["app_catalog_entries"] >= 300
    assert isinstance(summaries["reused"], int) and isinstance(summaries["withheld"], int), summaries
    app_content = s["capture"]["app_content"]
    assert app_content["enabled"] and app_content["running"], app_content
    assert 10 <= app_content["dwell_seconds"] <= 600, app_content
    if REQUIRE_MODEL:
        assert summaries["model_state"] != "unavailable", summaries


def test_warp_process_is_pinned_to_one_processor(pipe_ready):
    pid = int(os.environ.get("WARP_PID") or 0)
    if not pid:
        pytest.skip("WARP_PID not set")
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.restype = wt.HANDLE
    kernel32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
    kernel32.GetProcessAffinityMask.argtypes = [wt.HANDLE, ctypes.POINTER(ctypes.c_size_t), ctypes.POINTER(ctypes.c_size_t)]
    handle = kernel32.OpenProcess(0x1000, False, pid)          # PROCESS_QUERY_LIMITED_INFORMATION
    assert handle, ctypes.get_last_error()
    try:
        proc, system = ctypes.c_size_t(), ctypes.c_size_t()
        assert kernel32.GetProcessAffinityMask(handle, ctypes.byref(proc), ctypes.byref(system))
        assert _single_bit(proc.value), hex(proc.value)
    finally:
        kernel32.CloseHandle(handle)


def test_control_operations_are_refused_for_other_apps(pipe_ready):
    r = warp_pipe.call({"op": "Purge", "start": 1, "end": 2})
    assert not r["ok"] and r["error"]["code"] == "forbidden"
    r = warp_pipe.call({"op": "Pause", "minutes": 5})
    assert not r["ok"] and r["error"]["code"] == "forbidden"


def test_malformed_and_retired_requests_get_structured_errors(pipe_ready):
    assert warp_pipe.call("not json")["error"]["code"] == "invalid_json"
    assert warp_pipe.call({"op": "NoSuchOp"})["error"]["code"] == "unknown_op"
    for legacy in ("TopEntities", "QueryInferences", "GetRecentContext", "QueryTimeline"):
        assert warp_pipe.call({"op": legacy})["error"]["code"] == "unknown_op"
    assert warp_pipe.call({"op": "QueryActivity", "kinds": ["video"]})["error"]["code"] == "invalid_request"


def test_activity_and_context_contract(pipe_ready):
    page = warp_pipe.call({"op": "QueryActivity", "window_secs": 3600, "limit": 5}, as_standard_user=True)
    assert page["ok"], page
    assert isinstance(page["activities"], list)
    assert "next_cursor" in page
    ctx = warp_pipe.call({"op": "GetContextSummary", "window_secs": 1800, "wait_ms": 0}, as_standard_user=True)
    assert ctx["ok"], ctx
    c = ctx["context"]
    assert c["status"] in ("empty", "ready", "pending", "paused")
    assert isinstance(c["brief"], str) and isinstance(c["detailed"], str)
    assert isinstance(c["item_count"], int)
    history = warp_pipe.call({"op": "ListContextSummaries", "window_secs": 86400})
    assert history["ok"] and isinstance(history["summaries"], list)


def test_phase_c_candidate_contract_and_baseline_fallback(pipe_ready):
    deadline = time.monotonic() + 30
    while True:
        frozen = warp_pipe.call({"op": "GetSearchContext"})
        if frozen.get("error", {}).get("code") != "unavailable" or time.monotonic() >= deadline:
            break
        time.sleep(0.25)
    assert frozen["ok"] and not frozen["model_on_request_path"]
    assert frozen["context"]["schema"] == "warp.task-context.v1"
    response = warp_pipe.call({
        "op": "ScoreCandidates", "context_ref": frozen["context_ref"], "query": "unseen-budget",
        "candidates": [{"key": r"C:\WarpSynthetic\Unseen\unseen-budget.xlsx", "name": "unseen-budget.xlsx",
                        "base_score": 100, "exact": True}],
    })
    assert response["ok"] and response["exact_matches_first"]
    assert not response["query_and_candidates_persisted"]
    assert len(response["candidates"]) == 1
    assert 0 <= response["candidates"][0]["score_delta"] <= 8
    invalid = warp_pipe.call({"op": "ScoreCandidates", "context_ref": "unknown", "query": "budget",
                             "candidates": [{"key": r"C:\WarpSynthetic\budget.xlsx", "base_score": 100}]})
    assert invalid["error"]["code"] == "context_expired"


def test_phase_c_opaque_ids_work_for_an_independent_standard_user_client(pipe_ready):
    frozen = warp_pipe.call({"op": "GetSearchContext"}, as_standard_user=True)
    assert frozen["ok"] and frozen["capabilities"]["candidate_ids"]
    response = warp_pipe.call({
        "op": "ScoreCandidates", "context_ref": frozen["context_ref"], "query": "budget",
        "correlation": "candidate_id",
        "candidates": [
            {"candidate_id": "result-A", "key": r"C:\WarpSynthetic\Other\budget.xlsx", "base_score": 100},
            {"candidate_id": "result-B", "key": r"C:\WarpSynthetic\Other\.\budget.xlsx", "base_score": 15},
        ],
    }, as_standard_user=True)
    assert response["ok"], response
    by_id = {row["candidate_id"]: row for row in response["candidates"]}
    assert set(by_id) == {"result-A", "result-B"}
    assert by_id["result-A"]["key"] == by_id["result-B"]["key"]
    assert by_id["result-B"]["score_delta"] == 0


def _documents_dir() -> pathlib.Path:
    d = pathlib.Path(os.environ.get("USERPROFILE", str(pathlib.Path.home()))) / "Documents"
    d.mkdir(parents=True, exist_ok=True)
    return d


def _add_to_recent(path: pathlib.Path) -> None:
    """Registers `path` in Recent items, exactly as the shell does when the user opens it."""
    shell32 = ctypes.WinDLL("shell32")
    shell32.SHAddToRecentDocs.argtypes = [wt.UINT, wt.LPCWSTR]
    shell32.SHAddToRecentDocs(3, str(path))              # SHARD_PATHW


def test_a_recently_opened_document_gets_a_summary(pipe_ready):
    if pipe_ready.get("session_id", 0) == 0:
        pytest.skip("the job runs in Session 0 (services), where WARP by design records no user activity")
    folder = _documents_dir() / f"WarpCI-{uuid.uuid4().hex[:8]}"
    folder.mkdir()
    target = folder / "greenhouse-irrigation-plan.md"
    target.write_text(
        "# Greenhouse irrigation plan\n\n"
        "The greenhouse needs drip irrigation for 40 tomato plants. Water every morning for 12 minutes, "
        "check the soil moisture sensors on Fridays, and flush the filters once a month.\n", encoding="utf-8")
    try:
        _add_to_recent(target)
        deadline = time.monotonic() + (900 if REQUIRE_MODEL else 180)
        result = None
        while time.monotonic() < deadline:
            r = warp_pipe.call({"op": "GetSubjectSummaries", "keys": [str(target)]})
            result = r["results"][0]
            if result.get("found") and result.get("summary"):
                break
            time.sleep(3)
        assert result and result.get("found"), f"{target} never became a subject: {result}"
        summary = result.get("summary")
        assert summary, f"no summary for {target}: {result}"
        print(summary)
        assert summary["method"] in ("model", "extractive")
        # The version summarized is recorded with its last-write time (an unchanged file is never read again).
        assert summary.get("modified_ms") == target.stat().st_mtime_ns // 1_000_000, summary
        if REQUIRE_MODEL:
            assert summary["method"] == "model", summary
            text = (summary["brief"] + " " + summary["detailed"]).lower()
            assert any(k in text for k in ("irrigation", "greenhouse", "tomato", "water")), summary
        search = warp_pipe.call({"op": "SearchActivity", "query": "greenhouse irrigation"})
        assert any(r["subject"]["display"] == target.name for r in search["results"]), search
    finally:
        for p in folder.glob("*"):
            p.unlink(missing_ok=True)
        folder.rmdir()


def test_a_password_protected_document_leaves_no_trace(pipe_ready):
    if pipe_ready.get("session_id", 0) == 0:
        pytest.skip("the job runs in Session 0 (services), where WARP by design records no user activity")
    folder = _documents_dir() / f"WarpCI-{uuid.uuid4().hex[:8]}"
    folder.mkdir()
    # A password-protected Office document is an OLE compound file (the encrypted package) behind its OOXML name.
    target = folder / "salary-review-2027.docx"
    target.write_bytes(bytes.fromhex("D0CF11E0A1B11AE1") + bytes(1016))
    before = warp_pipe.call({"op": "GetStatus"})["store"]["withheld"]
    try:
        _add_to_recent(target)
        deadline = time.monotonic() + 120
        withheld = before
        while time.monotonic() < deadline and withheld == before:
            time.sleep(1)
            withheld = warp_pipe.call({"op": "GetStatus"})["store"]["withheld"]
        assert withheld == before + 1, f"the protected document was not withheld ({before} -> {withheld})"
        result = warp_pipe.call({"op": "GetSubjectSummaries", "keys": [str(target)]})["results"][0]
        assert not result.get("found"), result
        page = warp_pipe.call({"op": "QueryActivity", "window_secs": 3600, "limit": 500})
        assert page["ok"], page
        assert not any(target.name.lower() in (a["subject"]["key"] + " " + a["subject"]["display"]).lower()
                       for a in page["activities"]), page
        search = warp_pipe.call({"op": "SearchActivity", "query": "salary review"})
        assert not any(r["subject"]["display"] == target.name for r in search["results"]), search
    finally:
        for p in folder.glob("*"):
            p.unlink(missing_ok=True)
        folder.rmdir()


def test_an_app_launch_gets_its_catalog_summary(pipe_ready):
    if pipe_ready.get("session_id", 0) == 0:
        pytest.skip("the job runs in Session 0 (services)")
    proc = subprocess.Popen(["notepad.exe"])
    try:
        deadline = time.monotonic() + 60
        hit = None
        while time.monotonic() < deadline and not hit:
            r = warp_pipe.call({"op": "QueryActivity", "window_secs": 300, "kinds": ["app"], "limit": 50})
            hit = next((a for a in r.get("activities", []) if "notepad" in (a["subject"]["key"] + a["subject"]["display"]).lower()), None)
            if not hit:
                time.sleep(3)
        if not hit:
            pytest.xfail("notepad launch not recorded (no interactive desktop on this runner?)")
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline and not hit.get("summary"):
            r = warp_pipe.call({"op": "GetSubjectSummaries", "keys": [hit["subject"]["key"]]})
            hit["summary"] = r["results"][0].get("summary")
            time.sleep(2)
        assert hit["summary"] and hit["summary"]["method"] == "catalog", hit
    finally:
        proc.kill()
