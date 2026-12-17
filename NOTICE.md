# Third-party notices

WARP includes, or downloads at build time and ships, the components below. Release packages also
carry the upstream license texts in the `licenses` folder.

| Component | Version | Used for | License | Source |
| --- | --- | --- | --- | --- |
| SQLite (amalgamation `sqlite3.c`, `sqlite3.h`) | 3.47.2 | The activity store | Public domain | https://www.sqlite.org/copyright.html |
| llama.cpp and ggml (`llama.dll`, `mtmd.dll`, `ggml.dll`, `ggml-base.dll`, `ggml-cpu*.dll`; public headers in `third_party/llama.cpp`) | release b13408 | Running the Qwen3.5 models | MIT | https://github.com/ggml-org/llama.cpp |
| LLVM OpenMP runtime (`libomp.dll`, part of the llama.cpp release) | as shipped in b13408 | Runtime dependency of ggml | Apache-2.0 WITH LLVM-exception | https://github.com/llvm/llvm-project |
| Qwen3.5-2B (Qwen team, Alibaba Cloud), GGUF conversion by Unsloth (`unsloth/Qwen3.5-2B-GGUF`): `Qwen3.5-2B-Q4_K_M.gguf`, `mmproj-F16.gguf` | revision `f6d5376be1edb4d416d56da11e5397a961aca8ae` | Default summary model | Apache-2.0 | https://huggingface.co/unsloth/Qwen3.5-2B-GGUF |
| Qwen3.5-0.8B (Qwen team, Alibaba Cloud), GGUF conversion by Unsloth (`unsloth/Qwen3.5-0.8B-GGUF`): `Qwen3.5-0.8B-Q4_K_M.gguf`, `mmproj-F16.gguf` | revision `6ab461498e2023f6e3c1baea90a8f0fe38ab64d0` | Optional smaller model | Apache-2.0 | https://huggingface.co/unsloth/Qwen3.5-0.8B-GGUF |
| Microsoft Visual C++ runtime (`msvcp140.dll`, `vcruntime140.dll`, `vcruntime140_1.dll`) | from the Visual Studio build tools | Runtime dependency of the llama.cpp DLLs (`WARP!.exe` itself links the C++ runtime statically) | Visual Studio license terms (distributable code) | https://learn.microsoft.com/cpp/windows/redistributing-visual-cpp-files |

The model weights and the llama.cpp runtime are not stored in this repository. The build downloads
them from immutable URLs - Hugging Face commit revisions and the llama.cpp GitHub release - and
verifies each file's size and SHA-256 against `scripts/models.lock.json`
(`scripts/fetch_models.ps1`). They are redistributed unmodified.

The app catalog (`data/app_catalog.json`) was written for WARP. Product and company names in it are
trademarks of their respective owners and are used only to identify the apps it describes.

## SQLite

The author disclaims copyright to this source code. In place of a legal notice, here is a blessing:

> May you do good and not evil.
> May you find forgiveness for yourself and forgive others.
> May you share freely, never taking more than you give.

## llama.cpp and ggml (MIT)

```
MIT License

Copyright (c) 2023-2026 The ggml authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

Release packages: `licenses\llama.cpp-MIT.txt`.

## LLVM OpenMP runtime (Apache License 2.0 with LLVM Exceptions)

`libomp.dll` is part of the LLVM Project, licensed under the Apache License v2.0 with LLVM
Exceptions (https://llvm.org/LICENSE.txt). The full text ships with the llama.cpp release and in
release packages as `licenses\LLVM-OpenMP-Apache-2.0-with-LLVM-exception.txt`.

## Qwen3.5 models (Apache License 2.0)

Qwen3.5-2B and Qwen3.5-0.8B are Copyright Alibaba Cloud (Qwen team) and licensed under the Apache
License, Version 2.0 (https://www.apache.org/licenses/LICENSE-2.0); the GGUF conversions by Unsloth
are distributed under the same license. Release packages carry the license text as
`licenses\Qwen3.5-Apache-2.0.txt`.

Release packages include the default Qwen3.5-2B model. The Qwen3.5-0.8B model is an optional
download (`scripts\fetch_models.ps1 -Only qwen3.5-0.8b`).

## Microsoft Visual C++ runtime

`msvcp140.dll`, `vcruntime140.dll` and `vcruntime140_1.dll` are distributed app-locally next to the
llama.cpp DLLs as "Distributable Code" under the Microsoft Visual Studio license terms.
