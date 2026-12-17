#include "framework.h"
#include "InferenceWorker.h"
#include "WorkerIpc.h"
#include "Json.h"

#pragma warning(push)
#pragma warning(disable : 4996 4244 4267 4100)
#include "llama.h"
#include "mtmd.h"
#include "mtmd-helper.h"
#pragma warning(pop)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <string>
#include <vector>

namespace
{
#pragma warning(push)
#pragma warning(disable : 4996)
    struct Api
    {
#define WARP_LLAMA_FN(name) decltype(&::name) name = nullptr
        WARP_LLAMA_FN(ggml_backend_load_all_from_path);
        WARP_LLAMA_FN(ggml_backend_dev_count);
        WARP_LLAMA_FN(ggml_log_set);
        WARP_LLAMA_FN(llama_backend_init);
        WARP_LLAMA_FN(llama_log_set);
        WARP_LLAMA_FN(llama_model_default_params);
        WARP_LLAMA_FN(llama_context_default_params);
        WARP_LLAMA_FN(llama_sampler_chain_default_params);
        WARP_LLAMA_FN(llama_model_load_from_file);
        WARP_LLAMA_FN(llama_model_free);
        WARP_LLAMA_FN(llama_init_from_model);
        WARP_LLAMA_FN(llama_free);
        WARP_LLAMA_FN(llama_model_get_vocab);
        WARP_LLAMA_FN(llama_vocab_n_tokens);
        WARP_LLAMA_FN(llama_model_desc);
        WARP_LLAMA_FN(llama_model_n_ctx_train);
        WARP_LLAMA_FN(llama_n_ctx);
        WARP_LLAMA_FN(llama_tokenize);
        WARP_LLAMA_FN(llama_token_to_piece);
        WARP_LLAMA_FN(llama_vocab_is_eog);
        WARP_LLAMA_FN(llama_batch_get_one);
        WARP_LLAMA_FN(llama_decode);
        WARP_LLAMA_FN(llama_get_memory);
        WARP_LLAMA_FN(llama_memory_clear);
        WARP_LLAMA_FN(llama_sampler_chain_init);
        WARP_LLAMA_FN(llama_sampler_chain_add);
        WARP_LLAMA_FN(llama_sampler_init_grammar);
        WARP_LLAMA_FN(llama_sampler_init_greedy);
        WARP_LLAMA_FN(llama_sampler_init_penalties);
        WARP_LLAMA_FN(llama_sampler_sample);
    WARP_LLAMA_FN(llama_sampler_apply);
    WARP_LLAMA_FN(llama_sampler_accept);
    WARP_LLAMA_FN(llama_get_logits_ith);
        WARP_LLAMA_FN(llama_sampler_free);
        WARP_LLAMA_FN(mtmd_log_set);
        WARP_LLAMA_FN(mtmd_helper_log_set);
        WARP_LLAMA_FN(mtmd_context_params_default);
        WARP_LLAMA_FN(mtmd_init_from_file);
        WARP_LLAMA_FN(mtmd_free);
        WARP_LLAMA_FN(mtmd_support_vision);
        WARP_LLAMA_FN(mtmd_default_marker);
        WARP_LLAMA_FN(mtmd_bitmap_init);
        WARP_LLAMA_FN(mtmd_bitmap_free);
        WARP_LLAMA_FN(mtmd_input_chunks_init);
        WARP_LLAMA_FN(mtmd_input_chunks_free);
        WARP_LLAMA_FN(mtmd_tokenize);
        WARP_LLAMA_FN(mtmd_helper_eval_chunks);
        WARP_LLAMA_FN(mtmd_helper_get_n_tokens);
#undef WARP_LLAMA_FN
    };
#pragma warning(pop)

    Api g;
    HANDLE g_abort = nullptr;
    std::deque<std::string> g_log;          // recent warnings/errors from llama.cpp (diagnostics only)

    void LogCallback(ggml_log_level level, const char* text, void*)
    {
        if (!text || level < GGML_LOG_LEVEL_WARN) return;
        std::string s(text);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (s.empty()) return;
        if (s.size() > 300) s.resize(300);
        g_log.push_back(std::move(s));
        while (g_log.size() > 12) g_log.pop_front();
    }

    bool AbortCallback(void* data)
    {
        return data && WaitForSingleObject((HANDLE)data, 0) == WAIT_OBJECT_0;
    }

    bool Aborted() { return AbortCallback(g_abort); }

    std::string RecentLog()
    {
        std::string s;
        for (const std::string& l : g_log) { if (!s.empty()) s += " | "; s += l; }
        return s;
    }

    template <class T>
    bool Resolve(HMODULE m, const char* name, T& fn)
    {
        fn = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
        return fn != nullptr;
    }

    HMODULE LoadFrom(const std::wstring& dir, const wchar_t* file, bool optional)
    {
        const std::wstring full = dir + L"\\" + file;
        if (optional && GetFileAttributesW(full.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
        return LoadLibraryExW(full.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    }

    bool LoadRuntime(const std::wstring& dir, bool wantVision, std::string& error)
    {
        SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        AddDllDirectory(dir.c_str());
        // App-local VC++ runtime (when shipped) and OpenMP first, so every later dependency binds to them.
        for (const wchar_t* f : { L"vcruntime140.dll", L"vcruntime140_1.dll", L"msvcp140.dll" }) LoadFrom(dir, f, true);
        if (!LoadFrom(dir, L"libomp.dll", true) && GetFileAttributesW((dir + L"\\libomp.dll").c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            error = "libomp.dll failed to load (" + std::to_string(GetLastError()) + ")";
            return false;
        }
        HMODULE base = LoadFrom(dir, L"ggml-base.dll", false);
        HMODULE ggml = LoadFrom(dir, L"ggml.dll", false);
        HMODULE llama = LoadFrom(dir, L"llama.dll", false);
        if (!base || !ggml || !llama)
        {
            error = "llama.cpp runtime not found in the WARP folder (" + std::to_string(GetLastError()) + ")";
            return false;
        }
        bool ok = true;
        ok &= Resolve(ggml, "ggml_backend_load_all_from_path", g.ggml_backend_load_all_from_path);
        ok &= Resolve(ggml, "ggml_backend_dev_count", g.ggml_backend_dev_count);
        Resolve(base, "ggml_log_set", g.ggml_log_set);
        ok &= Resolve(llama, "llama_backend_init", g.llama_backend_init);
        Resolve(llama, "llama_log_set", g.llama_log_set);
        ok &= Resolve(llama, "llama_model_default_params", g.llama_model_default_params);
        ok &= Resolve(llama, "llama_context_default_params", g.llama_context_default_params);
        ok &= Resolve(llama, "llama_sampler_chain_default_params", g.llama_sampler_chain_default_params);
        ok &= Resolve(llama, "llama_model_load_from_file", g.llama_model_load_from_file);
        ok &= Resolve(llama, "llama_model_free", g.llama_model_free);
        ok &= Resolve(llama, "llama_init_from_model", g.llama_init_from_model);
        ok &= Resolve(llama, "llama_free", g.llama_free);
        ok &= Resolve(llama, "llama_model_get_vocab", g.llama_model_get_vocab);
        ok &= Resolve(llama, "llama_vocab_n_tokens", g.llama_vocab_n_tokens);
        ok &= Resolve(llama, "llama_model_desc", g.llama_model_desc);
        ok &= Resolve(llama, "llama_model_n_ctx_train", g.llama_model_n_ctx_train);
        ok &= Resolve(llama, "llama_n_ctx", g.llama_n_ctx);
        ok &= Resolve(llama, "llama_tokenize", g.llama_tokenize);
        ok &= Resolve(llama, "llama_token_to_piece", g.llama_token_to_piece);
        ok &= Resolve(llama, "llama_vocab_is_eog", g.llama_vocab_is_eog);
        ok &= Resolve(llama, "llama_batch_get_one", g.llama_batch_get_one);
        ok &= Resolve(llama, "llama_decode", g.llama_decode);
        ok &= Resolve(llama, "llama_get_memory", g.llama_get_memory);
        ok &= Resolve(llama, "llama_memory_clear", g.llama_memory_clear);
        ok &= Resolve(llama, "llama_sampler_chain_init", g.llama_sampler_chain_init);
        ok &= Resolve(llama, "llama_sampler_chain_add", g.llama_sampler_chain_add);
        ok &= Resolve(llama, "llama_sampler_init_grammar", g.llama_sampler_init_grammar);
        ok &= Resolve(llama, "llama_sampler_init_greedy", g.llama_sampler_init_greedy);
        ok &= Resolve(llama, "llama_sampler_init_penalties", g.llama_sampler_init_penalties);
        ok &= Resolve(llama, "llama_sampler_sample", g.llama_sampler_sample);
        ok &= Resolve(llama, "llama_sampler_apply", g.llama_sampler_apply);
        ok &= Resolve(llama, "llama_sampler_accept", g.llama_sampler_accept);
        ok &= Resolve(llama, "llama_get_logits_ith", g.llama_get_logits_ith);
        ok &= Resolve(llama, "llama_sampler_free", g.llama_sampler_free);
        if (!ok)
        {
            error = "llama.cpp runtime is missing expected exports (version mismatch)";
            return false;
        }
        if (g.llama_log_set) g.llama_log_set(LogCallback, nullptr);
        if (g.ggml_log_set) g.ggml_log_set(LogCallback, nullptr);
        const std::string dirUtf8 = WarpJson::WideToUtf8(dir);
        g.ggml_backend_load_all_from_path(dirUtf8.c_str());
        if (g.ggml_backend_dev_count() == 0)
        {
            error = "no llama.cpp CPU backend could be loaded for this processor";
            return false;
        }
        g.llama_backend_init();
        if (wantVision)
        {
            HMODULE mtmd = LoadFrom(dir, L"mtmd.dll", false);
            bool v = mtmd != nullptr;
            v = v && Resolve(mtmd, "mtmd_context_params_default", g.mtmd_context_params_default);
            v = v && Resolve(mtmd, "mtmd_init_from_file", g.mtmd_init_from_file);
            v = v && Resolve(mtmd, "mtmd_free", g.mtmd_free);
            v = v && Resolve(mtmd, "mtmd_support_vision", g.mtmd_support_vision);
            v = v && Resolve(mtmd, "mtmd_default_marker", g.mtmd_default_marker);
            v = v && Resolve(mtmd, "mtmd_bitmap_init", g.mtmd_bitmap_init);
            v = v && Resolve(mtmd, "mtmd_bitmap_free", g.mtmd_bitmap_free);
            v = v && Resolve(mtmd, "mtmd_input_chunks_init", g.mtmd_input_chunks_init);
            v = v && Resolve(mtmd, "mtmd_input_chunks_free", g.mtmd_input_chunks_free);
            v = v && Resolve(mtmd, "mtmd_tokenize", g.mtmd_tokenize);
            v = v && Resolve(mtmd, "mtmd_helper_eval_chunks", g.mtmd_helper_eval_chunks);
            v = v && Resolve(mtmd, "mtmd_helper_get_n_tokens", g.mtmd_helper_get_n_tokens);
            if (v)
            {
                Resolve(mtmd, "mtmd_log_set", g.mtmd_log_set);
                Resolve(mtmd, "mtmd_helper_log_set", g.mtmd_helper_log_set);
                if (g.mtmd_log_set) g.mtmd_log_set(LogCallback, nullptr);
                if (g.mtmd_helper_log_set) g.mtmd_helper_log_set(LogCallback, nullptr);
            }
            else g.mtmd_init_from_file = nullptr;   // vision unavailable; text keeps working
        }
        return true;
    }

    struct Engine
    {
        std::wstring modelPath, mmprojPath;
        int nCtx = 4096;
        int nBatch = 512;
        int imageMaxTokens = 256;
        llama_model* model = nullptr;
        llama_context* ctx = nullptr;
        const llama_vocab* vocab = nullptr;
        mtmd_context* mtmd = nullptr;
        bool visionTried = false;
        std::string visionError;
        std::string modelError;
        int64_t loadMs = 0, visionLoadMs = 0;
        std::string desc;
    };
    Engine e;

    int64_t SinceMs(std::chrono::steady_clock::time_point t)
    {
        return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
    }

    bool EnsureModel(std::string& error)
    {
        if (e.ctx) return true;
        if (!e.modelError.empty()) { error = e.modelError; return false; }
        const auto t0 = std::chrono::steady_clock::now();
        llama_model_params mp = g.llama_model_default_params();
        mp.n_gpu_layers = 0;
        mp.load_mode = LLAMA_LOAD_MODE_MMAP;
        const std::string path = WarpJson::WideToUtf8(e.modelPath);
        e.model = g.llama_model_load_from_file(path.c_str(), mp);
        if (!e.model)
        {
            e.modelError = "model failed to load: " + RecentLog();
            error = e.modelError;
            return false;
        }
        llama_context_params cp = g.llama_context_default_params();
        cp.n_ctx = (uint32_t)e.nCtx;
        cp.n_batch = (uint32_t)e.nBatch;
        cp.n_ubatch = (uint32_t)e.nBatch;
        cp.n_seq_max = 1;
        cp.n_threads = 1;
        cp.n_threads_batch = 1;
        cp.no_perf = true;
        cp.abort_callback = AbortCallback;
        cp.abort_callback_data = g_abort;
        e.ctx = g.llama_init_from_model(e.model, cp);
        if (!e.ctx)
        {
            g.llama_model_free(e.model);
            e.model = nullptr;
            e.modelError = "model context could not be created: " + RecentLog();
            error = e.modelError;
            return false;
        }
        e.vocab = g.llama_model_get_vocab(e.model);
        char d[256] = {};
        if (g.llama_model_desc(e.model, d, sizeof(d)) > 0) e.desc = d;
        e.loadMs = SinceMs(t0);
        return true;
    }

    bool EnsureVision(std::string& error)
    {
        if (e.mtmd) return true;
        if (e.visionTried) { error = e.visionError; return false; }
        e.visionTried = true;
        if (e.mmprojPath.empty() || !g.mtmd_init_from_file)
        {
            e.visionError = e.mmprojPath.empty() ? "no vision projector configured" : "mtmd runtime unavailable";
            error = e.visionError;
            return false;
        }
        const auto t0 = std::chrono::steady_clock::now();
        mtmd_context_params p = g.mtmd_context_params_default();
        p.use_gpu = false;
        p.print_timings = false;
        p.n_threads = 1;
        p.warmup = false;
        p.image_max_tokens = e.imageMaxTokens;
        const std::string path = WarpJson::WideToUtf8(e.mmprojPath);
        e.mtmd = g.mtmd_init_from_file(path.c_str(), e.model, p);
        if (!e.mtmd || !g.mtmd_support_vision(e.mtmd))
        {
            if (e.mtmd) { g.mtmd_free(e.mtmd); e.mtmd = nullptr; }
            e.visionError = "vision projector failed to load: " + RecentLog();
            error = e.visionError;
            return false;
        }
        e.visionLoadMs = SinceMs(t0);
        return true;
    }

    std::vector<llama_token> Tokenize(const std::string& s, bool parseSpecial)
    {
        std::vector<llama_token> out;
        if (s.empty()) return out;
        int n = g.llama_tokenize(e.vocab, s.data(), (int32_t)s.size(), nullptr, 0, false, parseSpecial);
        if (n < 0) n = -n;
        out.resize((size_t)n + 1);
        int r = g.llama_tokenize(e.vocab, s.data(), (int32_t)s.size(), out.data(), (int32_t)out.size(), false, parseSpecial);
        out.resize(r > 0 ? (size_t)r : 0);
        return out;
    }

    std::string Piece(llama_token t)
    {
        char buf[256];
        int n = g.llama_token_to_piece(e.vocab, t, buf, (int32_t)sizeof(buf), 0, false);
        if (n >= 0) return std::string(buf, (size_t)n);
        std::string big((size_t)(-n), '\0');
        n = g.llama_token_to_piece(e.vocab, t, &big[0], (int32_t)big.size(), 0, false);
        return n > 0 ? big.substr(0, (size_t)n) : std::string();
    }

    // Untrusted text placed into an image prompt (where the whole text is parsed for special tokens).
    std::string Defang(std::string s)
    {
        auto replaceAll = [&](const std::string& from, const std::string& to)
        {
            for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
        };
        replaceAll("<|", "< |");
        replaceAll("|>", "| >");
        replaceAll("<__media__>", "(media)");
        replaceAll("<think>", "(think)");
        replaceAll("</think>", "(/think)");
        return s;
    }

    std::string Error(const std::string& code, const std::string& detail)
    {
        std::string out;
        WarpJson::Writer w(out);
        w.BeginObject().KV("ok", false).KV("error", code);
        if (!detail.empty()) w.KV("detail", detail);
        w.EndObject();
        return out;
    }

    // Evaluates prompt tokens in n_batch slices; false = aborted or failed (code in `error`).
    bool EvalTokens(std::vector<llama_token>& tokens, std::string& error)
    {
        for (size_t off = 0; off < tokens.size();)
        {
            if (Aborted()) { error = "cancelled"; return false; }
            const int32_t n = (int32_t)(std::min<size_t>)((size_t)e.nBatch, tokens.size() - off);
#pragma warning(suppress : 4996)
            llama_batch b = g.llama_batch_get_one(tokens.data() + off, n);
#pragma warning(suppress : 4996)
            const int32_t r = g.llama_decode(e.ctx, b);
            if (r == 2 || Aborted()) { error = "cancelled"; return false; }
            if (r != 0) { error = "decode_failed"; return false; }
            off += (size_t)n;
        }
        return true;
    }

    WorkerIpc::Frame HandleGenerate(const WarpJson::Value& req, const std::string& payload)
    {
        WorkerIpc::Frame resp;
        std::string err;
        if (!EnsureModel(err)) { resp.header = Error("model_load_failed", err); return resp; }
        const std::string head = req.get("head").asString();
        std::string doc = req.get("doc").asString();
        const std::string tail = req.get("tail").asString();
        const std::string grammar = req.get("grammar").asString();
        const int maxTokens = (int)(std::max<int64_t>)(8, (std::min<int64_t>)(req.get("max_tokens").asInt64(256), 1024));
        const WarpJson::Value& image = req.get("image");
        const auto t0 = std::chrono::steady_clock::now();
        g.llama_memory_clear(g.llama_get_memory(e.ctx), true);

        int64_t promptTokens = 0, docTokens = 0, imageMs = 0;
        llama_pos nextPos = 0;          // position of the first generated token
        bool docTruncated = false;
        const int nCtx = (int)g.llama_n_ctx(e.ctx);
        if (image.isObject())
        {
            if (!EnsureVision(err)) { resp.header = Error("vision_unavailable", err); return resp; }
            const int64_t w = image.get("width").asInt64(0), h = image.get("height").asInt64(0);
            if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || (int64_t)payload.size() != w * h * 3)
            {
                resp.header = Error("bad_request", "image payload does not match its size");
                return resp;
            }
            const std::string text = head + Defang(doc) + tail;
            mtmd_bitmap* bmp = g.mtmd_bitmap_init((uint32_t)w, (uint32_t)h, reinterpret_cast<const unsigned char*>(payload.data()));
            mtmd_input_chunks* chunks = g.mtmd_input_chunks_init();
            mtmd_input_text in = { text.c_str(), text.size(), false, true };
            const mtmd_bitmap* bitmaps[1] = { bmp };
            int32_t r = (bmp && chunks) ? g.mtmd_tokenize(e.mtmd, chunks, &in, bitmaps, 1) : -1;
            if (r == 0)
            {
                promptTokens = (int64_t)g.mtmd_helper_get_n_tokens(chunks);
                if (promptTokens + maxTokens + 4 > nCtx) r = -100;
            }
            llama_pos nPast = 0;
            const auto ti = std::chrono::steady_clock::now();
            if (r == 0 && !Aborted()) r = g.mtmd_helper_eval_chunks(e.mtmd, e.ctx, chunks, 0, 0, e.nBatch, true, &nPast);
            imageMs = SinceMs(ti);
            if (chunks) g.mtmd_input_chunks_free(chunks);
            if (bmp) g.mtmd_bitmap_free(bmp);
            if (Aborted()) { resp.header = Error("cancelled", ""); return resp; }
            if (r == -100) { resp.header = Error("prompt_too_long", std::to_string(promptTokens) + " tokens"); return resp; }
            if (r != 0) { resp.header = Error("image_failed", "code " + std::to_string(r) + ": " + RecentLog()); return resp; }
            nextPos = nPast;            // M-RoPE: image tokens use fewer positions than tokens
        }
        else
        {
            std::vector<llama_token> h = Tokenize(head, true), d = Tokenize(doc, false), t = Tokenize(tail, true);
            const int budget = nCtx - maxTokens - 4;
            if ((int)(h.size() + t.size()) > budget)
            {
                resp.header = Error("prompt_too_long", std::to_string(h.size() + t.size()) + " instruction tokens");
                return resp;
            }
            const size_t room = (size_t)budget - h.size() - t.size();
            if (d.size() > room) { d.resize(room); docTruncated = true; }
            docTokens = (int64_t)d.size();
            std::vector<llama_token> all;
            all.reserve(h.size() + d.size() + t.size());
            all.insert(all.end(), h.begin(), h.end());
            all.insert(all.end(), d.begin(), d.end());
            all.insert(all.end(), t.begin(), t.end());
            promptTokens = (int64_t)all.size();
            if (!EvalTokens(all, err)) { resp.header = Error(err, RecentLog()); return resp; }
            nextPos = (llama_pos)all.size();
        }
        const int64_t promptMs = SinceMs(t0);

        // Sampling: repetition penalty + greedy. The JSON grammar is checked lazily (as llama.cpp's own
        // common sampler does): the greedy token is tested against the grammar alone, and only when it
        // is rejected is the grammar applied to the whole vocabulary (~248K tokens for Qwen3.5) and the
        // token chosen again. The output is identical to applying the grammar first, at a fraction of
        // the cost per token.
        llama_sampler* gs = nullptr;
        if (!grammar.empty())
        {
            gs = g.llama_sampler_init_grammar(e.vocab, grammar.c_str(), "root");
            if (!gs)
            {
                resp.header = Error("grammar_invalid", RecentLog());
                return resp;
            }
        }
        llama_sampler* chain = g.llama_sampler_chain_init(g.llama_sampler_chain_default_params());
        const int32_t nVocab = g.llama_vocab_n_tokens(e.vocab);
        g.llama_sampler_chain_add(chain, g.llama_sampler_init_penalties(nVocab, 64, 1.05f, 0.0f, 0.0f));
        g.llama_sampler_chain_add(chain, g.llama_sampler_init_greedy());
        std::vector<llama_token_data> candidates((size_t)nVocab);
        auto fill = [&](llama_token_data_array& cur) -> bool
        {
            const float* logits = g.llama_get_logits_ith(e.ctx, -1);
            if (!logits) return false;
            for (int32_t i = 0; i < nVocab; ++i) candidates[(size_t)i] = { i, logits[i], 0.0f };
            cur = { candidates.data(), candidates.size(), -1, false };
            return true;
        };

        const auto tg = std::chrono::steady_clock::now();
        std::string text;
        std::string stop = "max_tokens";
        int generated = 0;
        for (; generated < maxTokens; ++generated)
        {
            if (Aborted()) { stop = "cancelled"; break; }
            llama_token_data_array cur = {};
            if (!fill(cur)) { stop = "decode_failed"; break; }
            g.llama_sampler_apply(chain, &cur);
            if (cur.selected < 0 || (size_t)cur.selected >= cur.size) { stop = "decode_failed"; break; }
            llama_token tok = cur.data[cur.selected].id;
            if (gs)
            {
                llama_token_data one = { tok, 1.0f, 0.0f };
                llama_token_data_array single = { &one, 1, -1, false };
                g.llama_sampler_apply(gs, &single);
                if (std::isinf(single.data[0].logit) && single.data[0].logit < 0)
                {
                    if (!fill(cur)) { stop = "decode_failed"; break; }
                    g.llama_sampler_apply(gs, &cur);
                    g.llama_sampler_apply(chain, &cur);
                    if (cur.selected < 0 || (size_t)cur.selected >= cur.size) { stop = "decode_failed"; break; }
                    tok = cur.data[cur.selected].id;
                }
                g.llama_sampler_accept(gs, tok);
            }
            g.llama_sampler_accept(chain, tok);
            if (g.llama_vocab_is_eog(e.vocab, tok)) { stop = "eog"; break; }
            text += Piece(tok);
#pragma warning(suppress : 4996)
            llama_batch b = g.llama_batch_get_one(&tok, 1);
            llama_pos pos = nextPos;
            b.pos = &pos;               // explicit position (sequence 0, logits for this token)
#pragma warning(suppress : 4996)
            const int32_t r = g.llama_decode(e.ctx, b);
            if (r == 2 || Aborted()) { stop = "cancelled"; break; }
            if (r != 0) { stop = "decode_failed"; break; }
            ++nextPos;
        }
        if (gs) g.llama_sampler_free(gs);
        g.llama_sampler_free(chain);
        if (stop == "cancelled") { resp.header = Error("cancelled", ""); return resp; }
        if (stop == "decode_failed") { resp.header = Error("decode_failed", RecentLog()); return resp; }

        WarpJson::Writer w(resp.header);
        w.BeginObject().KV("ok", true).KV("text", text).KV("stop", stop).KV("prompt_tokens", promptTokens)
         .KV("doc_tokens", docTokens).KV("doc_truncated", docTruncated).KV("gen_tokens", (int64_t)generated)
         .KV("prompt_ms", promptMs).KV("gen_ms", SinceMs(tg)).KV("image_ms", imageMs).KV("load_ms", e.loadMs)
         .KV("vision_load_ms", e.visionLoadMs).KV("model", e.desc).EndObject();
        return resp;
    }
}

namespace InferenceWorker
{
    int RunWorker(int argc, wchar_t** argv)
    {
        WorkerIpc::WorkerArgs args;
        if (!WorkerIpc::ParseWorkerArgs(argc, argv, args)) return 2;
        WorkerIpc::PrepareWorkerProcess(args);
        g_abort = args.abort;
        e.modelPath = args.Option(L"model");
        e.mmprojPath = args.Option(L"mmproj");
        const std::wstring ctx = args.Option(L"ctx"), imt = args.Option(L"image-max-tokens");
        if (!ctx.empty()) e.nCtx = (std::max)(1024, (std::min)(_wtoi(ctx.c_str()), 32768));
        if (!imt.empty()) e.imageMaxTokens = (std::max)(64, (std::min)(_wtoi(imt.c_str()), 4096));
        std::wstring runtime = args.Option(L"runtime");
        if (runtime.empty())
        {
            wchar_t exe[MAX_PATH * 2] = {};
            GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
            runtime = exe;
            runtime.resize(runtime.find_last_of(L'\\'));
        }
        std::string loadError;
        const bool runtimeOk = LoadRuntime(runtime, !e.mmprojPath.empty(), loadError);
        {
            WorkerIpc::Frame hello;
            WarpJson::Writer w(hello.header);
            w.BeginObject().KV("hello", true).KV("mode", "inference").KV("pid", (int64_t)GetCurrentProcessId())
             .KV("integrity", WorkerIpc::CurrentIntegrity()).KV("runtime", runtimeOk);
            if (!runtimeOk) w.KV("error", loadError);
            w.EndObject();
            if (!WorkerIpc::WriteFrame(args.ipc, hello)) return 4;
        }
        for (;;)
        {
            WorkerIpc::Frame req;
            std::string err;
            if (!WorkerIpc::ReadFrame(args.ipc, req, err)) break;
            WorkerIpc::Frame resp;
            try
            {
                WarpJson::ParseResult pr = WarpJson::Parse(req.header);
                const std::string op = pr.ok ? pr.value.get("op").asString() : std::string();
                if (!runtimeOk) resp.header = Error("runtime_unavailable", loadError);
                else if (op == "generate") resp = HandleGenerate(pr.value, req.payload);
                else if (op == "ping")
                {
                    WarpJson::Writer w(resp.header);
                    w.BeginObject().KV("ok", true).KV("loaded", e.ctx != nullptr).KV("vision", e.mtmd != nullptr).KV("model", e.desc).EndObject();
                }
                else if (op == "load")
                {
                    std::string le;
                    if (EnsureModel(le) && (!pr.value.get("vision").asBool(false) || EnsureVision(le)))
                    {
                        WarpJson::Writer w(resp.header);
                        w.BeginObject().KV("ok", true).KV("load_ms", e.loadMs).KV("vision_load_ms", e.visionLoadMs)
                         .KV("model", e.desc).KV("n_ctx_train", (int64_t)g.llama_model_n_ctx_train(e.model)).EndObject();
                    }
                    else resp.header = Error("model_load_failed", le);
                }
                else resp.header = Error("bad_request", op.empty() ? "unparseable request" : "unknown op");
            }
            catch (const std::bad_alloc&) { resp = WorkerIpc::Frame(); resp.header = Error("out_of_memory", ""); }
            catch (...) { resp = WorkerIpc::Frame(); resp.header = Error("internal_error", "exception"); }
            if (!WorkerIpc::WriteFrame(args.ipc, resp)) break;
        }
        // Process exit releases the model mapping; explicit frees keep leak checkers quiet.
        if (e.mtmd) g.mtmd_free(e.mtmd);
        if (e.ctx) g.llama_free(e.ctx);
        if (e.model) g.llama_model_free(e.model);
        return 0;
    }
}
