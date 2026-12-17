# llama.cpp public headers (vendored)

These are the unmodified public C headers of [llama.cpp](https://github.com/ggml-org/llama.cpp)
at tag **b13408**, the exact release whose prebuilt Windows CPU runtime WARP ships
(`scripts/models.lock.json`, `runtimes`). WARP does not link llama.cpp: the inference worker loads
`llama.dll`, `mtmd.dll`, `ggml.dll`, `ggml-base.dll` and the `ggml-cpu*.dll` backends at run
time and resolves every function with `GetProcAddress`, typed from these declarations, so the
struct layouts used by WARP always match the shipped binaries.

| File | Upstream path |
|---|---|
| include/llama.h | include/llama.h |
| include/ggml.h, ggml-backend.h, ggml-alloc.h, ggml-opt.h, ggml-cpu.h, gguf.h | ggml/include/ |
| include/mtmd.h, mtmd-helper.h | tools/mtmd/ |

License: MIT (see `LICENSE`). When the runtime pin changes, replace all headers with the ones
from the new tag.
