# WARP tests

The full description - test layers, the labeled corpus, quality gates, CI, requirements
traceability and a catalog of every test - is in [../TESTING.md](../TESTING.md).

| Path | Contents |
| --- | --- |
| `WarpTests.vcxproj`, `WarpTests.h`, `WarpTests.Main.cpp`, `WarpTests.rc` | The native test runner (`WarpTests.exe`): product sources + tests in one executable that also serves as the sandboxed worker; embeds the app catalog |
| `WarpTests.Json.cpp`, `WarpTests.Canon.cpp` | JSON, URL canonicalization, keys, document-name resolution, focus, print and file rules, web pages and browser profiles, app-window titles and reading |
| `WarpTests.Evidence.cpp`, `WarpTests.Search.cpp` | Provenance, episodes, coverage, aliases, purge floors; search context and `ScoreCandidates` (also `/search-replay` for the Phase C evaluator) |
| `WarpTests.Worker.cpp`, `WarpTests.CpuLimit.cpp` | Sandboxed worker processes and their protocol; single-processor pinning and balancing |
| `WarpTests.Content.cpp` | Text and image extraction in the content worker |
| `WarpTests.Prompts.cpp` | Prompts, validation, redaction, fallbacks; content sketches; the app catalog |
| `WarpTests.Store.cpp`, `WarpTests.Summary.cpp`, `WarpTests.Api.cpp` | Store v7 (and the v6 upgrade, withheld documents, app windows), the summary engine (without a model), API v3 |
| `WarpTests.Model.cpp` | The real-model suite (llama.cpp + Qwen3.5) |
| `WarpTests.Ui.cpp` | The window's views built from API responses, their RTF, and a RichEdit round trip |
| `fixtures\content\` | The synthetic labeled corpus (`labels.json`, `make_fixtures.py`) |
| `fixtures\phase_c_search.jsonl` | Phase C search corpus |
| `eval\` | Summary quality (`summary_quality.py`, `summary_gates.json`) and Phase C search quality evaluators, with their own tests |
| `python\` | Catalog and corpus checks, the live API integration test, `warp_pipe.py` (reference pipe client) |
| `run_tests.py`, `run_tests.ps1`, `pytest.ini`, `requirements.txt` | Python test runner and dependencies |

```powershell
build\tests\x64\Release\WarpTests.exe                 # native tests (/filter, /list, /report, /timeout)
python tests\run_tests.py                             # Python tests
python tests\eval\summary_quality.py --warp-exe "x64\Release\WARP!.exe"
```
