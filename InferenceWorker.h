#pragma once
// InferenceWorker - the `WARP!.exe --inference-worker` process (see WorkerIpc.h for the sandbox).
//
// Loads the pinned llama.cpp runtime (llama.dll, mtmd.dll, ggml*.dll) from WARP's own directory at
// run time, then serves generation requests one at a time with ONE thread:
//
//   {"op":"generate","head":..., "doc":..., "tail":..., "grammar":..., "max_tokens":N,
//    "image":{"width":W,"height":H}}  (+ RGB24 payload when "image" is present)
//
// `head` and `tail` are WARP-authored prompt text (special tokens parsed); `doc` is untrusted
// content and is tokenized WITHOUT special-token parsing, so text such as "<|im_end|>" inside a
// document can never break out of its slot. When the prompt would not fit the context window the
// document is cut at a token boundary. Output is constrained by a GBNF grammar and decoded
// greedily (deterministic). The model is loaded lazily and the vision projector only when the
// first image request arrives. The parent's abort event interrupts prompt evaluation and
// generation between graph computations.

namespace InferenceWorker
{
    // argv: --inference-worker --ipc <h> --abort <h> --affinity <hex> --parent <pid>
    //       --runtime <dir> --model <gguf> [--mmproj <gguf>] [--ctx <n>] [--image-max-tokens <n>]
    int RunWorker(int argc, wchar_t** argv);
}
