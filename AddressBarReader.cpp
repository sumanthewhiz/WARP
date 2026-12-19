#include "framework.h"
#include "AddressBarReader.h"

#include <objbase.h>
#include <oleauto.h>
#include <UIAutomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <climits>
#include <cwchar>
#include <deque>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uiautomationcore.lib")

using Microsoft::WRL::ComPtr;

#ifndef UIA_E_ELEMENTNOTAVAILABLE
#define UIA_E_ELEMENTNOTAVAILABLE ((HRESULT)0x80040201L)
#endif
#ifndef UIA_E_TIMEOUT
#define UIA_E_TIMEOUT ((HRESULT)0x80131505L)
#endif

namespace
{
    constexpr int       kMaxNodes      = 600;    // elements examined per walk
    constexpr int       kMaxDepth      = 16;
    constexpr int       kMaxChildren   = 100;    // children enumerated per element
    constexpr ULONGLONG kWalkBudgetMs  = 2500;   // wall-clock budget per walk
    constexpr size_t    kMaxCachedBars = 16;     // per-window address-bar elements kept

    // Web content and heavy frame subtrees that never contain the address bar or a private marker.
    const wchar_t* const kSkipClasses[] =
    {
        L"Chrome_RenderWidgetHostHWND", L"Intermediate D3D Window", L"ContentsWebView",
        L"ContentsContainerView", L"BookmarkBarView", L"SidePanel", L"InfoBarContainerView",
        L"DownloadShelfView",
    };
    const wchar_t* const kSkipAutomationIds[] =
    {
        L"PersonalToolbar", L"sidebar-box", L"tabbrowser-tabs", L"tabbrowser-arrowscrollbox",
    };

    struct NameToken { const wchar_t* text; bool prefix; };
    // Lowercase names browsers give their private-window indicator. Brand terms are rarely translated;
    // a few common translations of "Incognito" are included (best effort).
    const NameToken kPrivateNames[] =
    {
        { L"incognito", false }, { L"inkognito", false }, { L"inc\u00F3gnito", false },
        { L"inprivate", true }, { L"private browsing", false }, { L"private window", false },
        { L"navigation priv\u00E9e", false }, { L"privater modus", false }, { L"navegaci\u00F3n privada", false },
        { L"\u0438\u043D\u043A\u043E\u0433\u043D\u0438\u0442\u043E", false },          // ru
        { L"\u65E0\u75D5", true },                                                    // zh-CN
        { L"\u30B7\u30FC\u30AF\u30EC\u30C3\u30C8", true },                            // ja
        { L"\uC2DC\uD06C\uB9BF", true },                                              // ko
    };

    // Window-name suffixes (after the browser brand) that mark a private window.
    const wchar_t* const kPrivateRootSuffixes[] =
    {
        L"(incognito)", L"(inkognito)", L"(inc\u00F3gnito)", L"(private)",
        L"(\u0438\u043D\u043A\u043E\u0433\u043D\u0438\u0442\u043E)", L"private browsing",
    };

    bool IsInvisible(wchar_t c)
    {
        return c == 0x00AD || c == 0x061C || c == 0x180E || (c >= 0x200B && c <= 0x200F) ||
               (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x2064) || (c >= 0x2066 && c <= 0x2069) ||
               c == 0xFEFF;
    }

    bool IsBlank(wchar_t c)
    {
        return c <= 0x20 || c == 0x7F || c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
               c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
    }

    // Invisible characters removed, blanks collapsed to one ' ', trimmed, lowercased.
    std::wstring Clean(const std::wstring& s)
    {
        std::wstring out;
        out.reserve(s.size());
        bool pendingSpace = false;
        for (wchar_t c : s)
        {
            if (IsInvisible(c))
                continue;
            if (IsBlank(c))
            {
                pendingSpace = !out.empty();
                continue;
            }
            if (pendingSpace)
            {
                out.push_back(L' ');
                pendingSpace = false;
            }
            out.push_back(c);
        }
        if (!out.empty())
            CharLowerBuffW(&out[0], static_cast<DWORD>(out.size()));
        return out;
    }

    std::wstring LowerCopy(std::wstring s)
    {
        if (!s.empty())
            CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
        return s;
    }

    bool StartsWith(const std::wstring& s, const std::wstring& prefix)
    {
        return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
    }

    bool EndsWith(const std::wstring& s, const wchar_t* suffix)
    {
        const size_t n = wcslen(suffix);
        return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
    }

    template <size_t N>
    bool InList(const std::wstring& s, const wchar_t* const (&list)[N])
    {
        if (s.empty())
            return false;
        for (const wchar_t* item : list)
        {
            if (s == item)
                return true;
        }
        return false;
    }

    std::wstring TakeBstr(BSTR b)
    {
        std::wstring s;
        if (b)
        {
            s.assign(b, SysStringLen(b));
            SysFreeString(b);
        }
        return s;
    }

    struct Props
    {
        CONTROLTYPEID type = 0;
        std::wstring  cls, aid, name;
    };

    Props ReadCached(IUIAutomationElement* el)
    {
        Props p;
        if (!el)
            return p;
        if (FAILED(el->get_CachedControlType(&p.type)))
            p.type = 0;
        BSTR b = nullptr;
        if (SUCCEEDED(el->get_CachedClassName(&b)))
            p.cls = TakeBstr(b);
        b = nullptr;
        if (SUCCEEDED(el->get_CachedAutomationId(&b)))
            p.aid = TakeBstr(b);
        b = nullptr;
        if (SUCCEEDED(el->get_CachedName(&b)))
            p.name = TakeBstr(b);
        return p;
    }

    std::wstring CachedValue(IUIAutomationElement* el)
    {
        std::wstring out;
        VARIANT v;
        VariantInit(&v);
        if (SUCCEEDED(el->GetCachedPropertyValue(UIA_ValueValuePropertyId, &v)) && v.vt == VT_BSTR && v.bstrVal)
            out.assign(v.bstrVal, SysStringLen(v.bstrVal));
        VariantClear(&v);
        return out;
    }

    bool CachedFocus(IUIAutomationElement* el)
    {
        BOOL focused = FALSE;
        return SUCCEEDED(el->get_CachedHasKeyboardFocus(&focused)) && focused != FALSE;
    }

    // Only structural containers are expanded; leaves (buttons, text, lists, documents, tab lists, ...)
    // are examined but never entered.
    bool IsContainer(CONTROLTYPEID t)
    {
        switch (t)
        {
        case 0:
        case UIA_WindowControlTypeId:
        case UIA_PaneControlTypeId:
        case UIA_GroupControlTypeId:
        case UIA_ToolBarControlTypeId:
        case UIA_CustomControlTypeId:
        case UIA_ComboBoxControlTypeId:
        case UIA_HeaderControlTypeId:
            return true;
        default:
            return false;
        }
    }

    AddressBarReader::Status StatusFromHr(HRESULT hr, HWND root)
    {
        if (hr == UIA_E_TIMEOUT || hr == RPC_E_TIMEOUT || hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT))
            return AddressBarReader::Status::Timeout;
        if (!IsWindow(root))
            return AddressBarReader::Status::NoWindow;
        return AddressBarReader::Status::Failed;
    }

    bool Cancelled(const std::atomic<bool>* cancel)
    {
        return cancel != nullptr && cancel->load();
    }
}

struct AddressBarReader::Impl
{
    ComPtr<IUIAutomation>             automation;
    ComPtr<IUIAutomationCacheRequest> cache;
    ComPtr<IUIAutomationCacheRequest> textCache;   // window text walks: control type, name, offscreen, password
    ComPtr<IUIAutomationTreeWalker>   walker;

    struct Bar
    {
        HWND                          root = nullptr;
        ComPtr<IUIAutomationElement>  el;
        ULONGLONG                     lastUse = 0;
    };
    std::vector<Bar> bars;

    Bar* FindBar(HWND root)
    {
        for (Bar& b : bars)
        {
            if (b.root == root)
                return &b;
        }
        return nullptr;
    }

    void Remember(HWND root, const ComPtr<IUIAutomationElement>& el)
    {
        if (Bar* existing = FindBar(root))
        {
            existing->el = el;
            existing->lastUse = GetTickCount64();
            return;
        }
        if (bars.size() >= kMaxCachedBars)
        {
            size_t oldest = 0;
            for (size_t i = 1; i < bars.size(); ++i)
            {
                if (bars[i].lastUse < bars[oldest].lastUse)
                    oldest = i;
            }
            bars.erase(bars.begin() + static_cast<std::ptrdiff_t>(oldest));
        }
        Bar b;
        b.root = root;
        b.el = el;
        b.lastUse = GetTickCount64();
        bars.push_back(std::move(b));
    }

    void Walk(HWND root, bool checkPrivate, bool probe, const std::atomic<bool>* cancel, Result& r);
};

void AddressBarReader::Impl::Walk(HWND root, bool checkPrivate, bool probe, const std::atomic<bool>* cancel, Result& r)
{
    struct Node
    {
        ComPtr<IUIAutomationElement> el;
        int                          depth = 0;
        bool                         underToolbar = false;
    };

    ComPtr<IUIAutomationElement> rootEl;
    HRESULT hr = automation->ElementFromHandleBuildCache(reinterpret_cast<UIA_HWND>(root), cache.Get(),
                                                         rootEl.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !rootEl)
    {
        r.status = FAILED(hr) ? StatusFromHr(hr, root) : Status::Failed;
        return;
    }
    const Props rootProps = ReadCached(rootEl.Get());
    r.rootName = rootProps.name;
    bool privateFound = checkPrivate && RootNameMarksPrivate(rootProps.name);

    std::deque<Node> queue;
    Node first;
    first.el = rootEl;
    queue.push_back(std::move(first));

    ComPtr<IUIAutomationElement> best;
    int bestScore = 0;
    int bestDepth = INT_MAX;
    bool complete = false, timedOut = false, partialFailure = false;
    const ULONGLONG deadline = GetTickCount64() + kWalkBudgetMs;

    while (!queue.empty())
    {
        if (Cancelled(cancel))
        {
            r.status = Status::Cancelled;
            return;
        }
        if (r.nodesVisited >= kMaxNodes || GetTickCount64() > deadline)
            break;                                                    // budget exhausted: incomplete
        if (bestScore >= 3 && (probe || !checkPrivate || privateFound))
        {
            complete = true;                                          // nothing left to learn
            break;
        }
        if (bestScore >= 3 && queue.front().depth > bestDepth)
        {
            complete = true;                                          // every frame element up to the omnibox level was seen
            break;
        }

        Node n = std::move(queue.front());
        queue.pop_front();
        ++r.nodesVisited;
        const Props p = n.depth == 0 ? rootProps : ReadCached(n.el.Get());

        if (n.depth > 0)
        {
            if (p.type == UIA_EditControlTypeId)
            {
                int score = 0;
                if (p.cls == L"OmniboxViewViews" || p.aid == L"urlbar-input")
                    score = 3;
                else if (n.underToolbar && !probe)
                    score = 1;
                if (score > bestScore)
                {
                    best = n.el;
                    bestScore = score;
                    bestDepth = n.depth;
                }
            }
            if (checkPrivate && !privateFound &&
                (IsPrivateMarkerToken(p.aid) || IsPrivateMarkerToken(p.cls) || IsPrivateMarkerName(p.name)))
            {
                privateFound = true;
            }
        }

        // Never enter web content (Document, render widget host) or heavy non-chrome subtrees.
        if (!IsContainer(p.type) || n.depth >= kMaxDepth)
            continue;
        if (InList(p.cls, kSkipClasses) || InList(p.aid, kSkipAutomationIds))
            continue;
        if (bestScore >= 3 && n.depth >= bestDepth)
            continue;

        const bool underToolbar = n.underToolbar || p.type == UIA_ToolBarControlTypeId;
        ComPtr<IUIAutomationElement> child;
        hr = walker->GetFirstChildElementBuildCache(n.el.Get(), cache.Get(), child.ReleaseAndGetAddressOf());
        int count = 0;
        while (SUCCEEDED(hr) && child && count < kMaxChildren)
        {
            Node c;
            c.el = child;
            c.depth = n.depth + 1;
            c.underToolbar = underToolbar;
            queue.push_back(std::move(c));
            ++count;
            if (Cancelled(cancel))
                break;
            ComPtr<IUIAutomationElement> next;
            hr = walker->GetNextSiblingElementBuildCache(child.Get(), cache.Get(), next.ReleaseAndGetAddressOf());
            child = next;
        }
        if (FAILED(hr) && hr != UIA_E_ELEMENTNOTAVAILABLE)
        {
            const Status st = StatusFromHr(hr, root);
            if (st == Status::Timeout)
            {
                timedOut = true;
                break;
            }
            if (st == Status::NoWindow)
            {
                r.status = st;
                return;
            }
            partialFailure = true;                                    // keep walking other branches
        }
    }
    if (queue.empty() && !timedOut)
        complete = true;

    if (best && (!probe || bestScore >= 3))
    {
        r.foundAddressBar = true;
        r.value = CachedValue(best.Get());
        r.valueHasFocus = CachedFocus(best.Get());
        Remember(root, best);
    }
    if (checkPrivate)
        r.privateVerdict = privateFound ? 1 : ((complete && !partialFailure) ? 0 : -1);
    if (timedOut)
        r.status = Status::Timeout;
    else if (partialFailure && !r.foundAddressBar)
        r.status = Status::Failed;
    else
        r.status = Status::Ok;
}

AddressBarReader::AddressBarReader() : m(new Impl())
{
}

AddressBarReader::~AddressBarReader()
{
    Shutdown();
}

bool AddressBarReader::Init(DWORD timeoutMs)
{
    Shutdown();

    // CUIAutomation8 (Windows 8+) exposes IUIAutomation2 with connection / transaction timeouts, so a
    // hung browser costs at most ~timeoutMs per call instead of the 20 s default.
    ComPtr<IUIAutomation2> automation2;
    HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation2));
    if (SUCCEEDED(hr) && automation2)
    {
        automation2->put_ConnectionTimeout(timeoutMs);
        automation2->put_TransactionTimeout(timeoutMs);
        m->automation = automation2;
    }
    else
    {
        hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m->automation));
        if (FAILED(hr) || !m->automation)
        {
            Shutdown();
            return false;
        }
    }

    if (FAILED(m->automation->CreateCacheRequest(m->cache.ReleaseAndGetAddressOf())) || !m->cache)
    {
        Shutdown();
        return false;
    }
    const PROPERTYID props[] =
    {
        UIA_ControlTypePropertyId, UIA_ClassNamePropertyId, UIA_AutomationIdPropertyId,
        UIA_NamePropertyId, UIA_ValueValuePropertyId, UIA_HasKeyboardFocusPropertyId,
    };
    for (PROPERTYID id : props)
    {
        if (FAILED(m->cache->AddProperty(id)))
        {
            Shutdown();
            return false;
        }
    }
    if (FAILED(m->automation->get_ControlViewWalker(m->walker.ReleaseAndGetAddressOf())) || !m->walker)
    {
        Shutdown();
        return false;
    }
    // Optional: without it ReadWindowText reads current properties (more cross-process calls).
    if (SUCCEEDED(m->automation->CreateCacheRequest(m->textCache.ReleaseAndGetAddressOf())) && m->textCache)
    {
        for (PROPERTYID id : { UIA_ControlTypePropertyId, UIA_NamePropertyId, UIA_IsOffscreenPropertyId, UIA_IsPasswordPropertyId,
                               UIA_IsTextPatternAvailablePropertyId })
            if (FAILED(m->textCache->AddProperty(id))) { m->textCache.Reset(); break; }
    }
    return true;
}

void AddressBarReader::Shutdown()
{
    if (!m)
        return;
    m->bars.clear();
    m->walker.Reset();
    m->textCache.Reset();
    m->cache.Reset();
    m->automation.Reset();
}

bool AddressBarReader::Ready() const
{
    return m && m->automation && m->cache && m->walker;
}

AddressBarReader::Result AddressBarReader::Read(HWND root, bool checkPrivate, const std::atomic<bool>* cancel)
{
    Result r;
    if (!Ready())
    {
        r.status = Status::Unavailable;
        return r;
    }
    if (!root || !IsWindow(root))
    {
        Forget(root);
        r.status = Status::NoWindow;
        return r;
    }

    if (!checkPrivate)
    {
        if (Impl::Bar* bar = m->FindBar(root))
        {
            ComPtr<IUIAutomationElement> fresh;
            const HRESULT hr = bar->el->BuildUpdatedCache(m->cache.Get(), fresh.ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr) && fresh)
            {
                CONTROLTYPEID type = 0;
                if (SUCCEEDED(fresh->get_CachedControlType(&type)) && type == UIA_EditControlTypeId)
                {
                    bar->lastUse = GetTickCount64();
                    r.status = Status::Ok;
                    r.fromCache = true;
                    r.foundAddressBar = true;
                    r.value = CachedValue(fresh.Get());
                    r.valueHasFocus = CachedFocus(fresh.Get());
                    return r;
                }
            }
            else if (FAILED(hr) && StatusFromHr(hr, root) == Status::Timeout)
            {
                r.status = Status::Timeout;
                return r;
            }
            Forget(root);                                             // stale element: walk again
        }
    }

    m->Walk(root, checkPrivate, false, cancel, r);
    return r;
}

AddressBarReader::Result AddressBarReader::Probe(HWND root, const std::atomic<bool>* cancel)
{
    Result r;
    if (!Ready())
    {
        r.status = Status::Unavailable;
        return r;
    }
    if (!root || !IsWindow(root))
    {
        r.status = Status::NoWindow;
        return r;
    }
    m->Walk(root, false, true, cancel, r);
    return r;
}

std::wstring AddressBarReader::BareHost(const std::wstring& host)
{
    std::wstring h = LowerCopy(host);
    if (StartsWith(h, L"www.")) h.erase(0, 4);
    return h;
}

std::wstring AddressBarReader::UrlHost(const std::wstring& url)
{
    const size_t sep = url.find(L"://");
    if (sep == std::wstring::npos) return std::wstring();
    const std::wstring scheme = LowerCopy(url.substr(0, sep));
    if (scheme != L"http" && scheme != L"https") return std::wstring();
    size_t begin = sep + 3;
    size_t end = url.find_first_of(L"/?#", begin);
    if (end == std::wstring::npos) end = url.size();
    const size_t at = url.rfind(L'@', end);
    if (at != std::wstring::npos && at >= begin && at < end) begin = at + 1;
    if (begin < end && url[begin] == L'[')
    {
        const size_t close = url.find(L']', begin);
        if (close != std::wstring::npos && close < end) end = close + 1;
    }
    else
    {
        const size_t colon = url.find(L':', begin);
        if (colon != std::wstring::npos && colon < end) end = colon;
    }
    return BareHost(url.substr(begin, end - begin));
}

std::vector<size_t> AddressBarReader::PageDocumentOrder(const std::vector<PageDocument>& documents)
{
    std::vector<size_t> order;
    bool anyMatch = false;
    for (size_t i = 0; i < documents.size(); ++i)
    {
        if (!documents[i].onScreen || documents[i].area <= 0) continue;
        order.push_back(i);
        anyMatch = anyMatch || documents[i].hostMatch;
    }
    if (anyMatch)
        order.erase(std::remove_if(order.begin(), order.end(), [&](size_t i) { return !documents[i].hostMatch; }), order.end());
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return documents[a].area > documents[b].area; });
    if (!anyMatch && order.size() > 1) order.resize(1);
    return order;
}

namespace
{
    bool HasVisibleText(const std::wstring& s)
    {
        for (wchar_t c : s)
        {
            if (!IsBlank(c) && !IsInvisible(c)) return true;
        }
        return false;
    }

    bool IsTimeout(HRESULT hr)
    {
        return hr == UIA_E_TIMEOUT || hr == RPC_E_TIMEOUT || hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }

    struct DocumentRead
    {
        enum class Source { None, Pattern, Names, Cancelled } source = Source::None;
        bool hasPattern = false;
        bool timedOut = false;
    };

    // Text of one document: its TextPattern, else the names of its text, link and list-item elements
    // (a bounded pre-order walk within the read's time budget).
    DocumentRead ReadDocument(IUIAutomationElement* doc, IUIAutomationTreeWalker* walker, size_t maxChars,
                              ULONGLONG started, const std::atomic<bool>* cancel, std::wstring& text)
    {
        DocumentRead r;
        text.clear();
        ComPtr<IUIAutomationTextPattern> pattern;
        HRESULT hr = doc->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(pattern.GetAddressOf()));
        r.timedOut = IsTimeout(hr);
        if (SUCCEEDED(hr) && pattern)
        {
            r.hasPattern = true;
            ComPtr<IUIAutomationTextRange> range;
            hr = pattern->get_DocumentRange(range.GetAddressOf());
            r.timedOut = r.timedOut || IsTimeout(hr);
            if (SUCCEEDED(hr) && range)
            {
                BSTR b = nullptr;
                hr = range->GetText(static_cast<int>((std::min<size_t>)(maxChars, 200000)), &b);
                r.timedOut = r.timedOut || IsTimeout(hr);
                if (SUCCEEDED(hr) && b)
                {
                    text.assign(b, SysStringLen(b));
                    SysFreeString(b);
                }
            }
        }
        if (HasVisibleText(text))
        {
            r.source = DocumentRead::Source::Pattern;
            return r;
        }
        text.clear();

        std::vector<ComPtr<IUIAutomationElement>> stack;
        stack.push_back(doc);
        int visited = 0;
        while (!stack.empty() && text.size() < maxChars && visited < kMaxNodes * 4)
        {
            if (Cancelled(cancel))
            {
                text.clear();
                r.source = DocumentRead::Source::Cancelled;
                return r;
            }
            if (GetTickCount64() - started > kWalkBudgetMs * 2) break;
            ComPtr<IUIAutomationElement> el = stack.back();
            stack.pop_back();
            ++visited;
            CONTROLTYPEID t = 0;
            if (SUCCEEDED(el->get_CurrentControlType(&t)) && (t == UIA_TextControlTypeId || t == UIA_HyperlinkControlTypeId ||
                                                             t == UIA_ListItemControlTypeId))
            {
                BSTR name = nullptr;
                if (SUCCEEDED(el->get_CurrentName(&name)) && name)
                {
                    const UINT len = SysStringLen(name);
                    if (len > 0)
                    {
                        if (!text.empty()) text.push_back(L'\n');
                        text.append(name, len);
                    }
                    SysFreeString(name);
                }
                if (t == UIA_TextControlTypeId) continue;
            }
            // Children in document order (pushed in reverse onto the stack).
            std::vector<ComPtr<IUIAutomationElement>> children;
            ComPtr<IUIAutomationElement> child;
            hr = walker->GetFirstChildElement(el.Get(), child.GetAddressOf());
            if (FAILED(hr))
            {
                r.timedOut = r.timedOut || IsTimeout(hr);
                continue;
            }
            while (child && children.size() < static_cast<size_t>(kMaxChildren))
            {
                children.push_back(child);
                ComPtr<IUIAutomationElement> next;
                if (FAILED(walker->GetNextSiblingElement(child.Get(), next.GetAddressOf()))) break;
                child = next;
            }
            for (auto it = children.rbegin(); it != children.rend(); ++it) stack.push_back(*it);
        }
        if (text.size() > maxChars) text.resize(maxChars);
        if (!HasVisibleText(text)) text.clear();
        r.source = text.empty() ? DocumentRead::Source::None : DocumentRead::Source::Names;
        return r;
    }
}

AddressBarReader::Status AddressBarReader::ReadPageText(HWND root, size_t maxChars, const std::atomic<bool>* cancel,
                                                        std::wstring& text, const std::wstring& pageHost, std::string* detail)
{
    text.clear();
    if (detail) detail->clear();
    if (!Ready()) return Status::Unavailable;
    if (!IsWindow(root)) return Status::NoWindow;
    const ULONGLONG started = GetTickCount64();
    auto note = [detail](const std::string& s)
    {
        if (!detail) return;
        if (!detail->empty()) detail->append(", ");
        detail->append(s);
    };
    // Reading a whole document takes longer than an address-bar read, and the first request for a tab can
    // make Chromium build its accessibility tree: widen the per-call and connection UIA timeouts for this
    // read only (restored on every return path).
    ComPtr<IUIAutomation2> timeouts;
    DWORD previousTimeout = 0, previousConnection = 0;
    if (SUCCEEDED(m->automation.As(&timeouts)) && timeouts)
    {
        if (SUCCEEDED(timeouts->get_TransactionTimeout(&previousTimeout))) timeouts->put_TransactionTimeout(4000);
        if (SUCCEEDED(timeouts->get_ConnectionTimeout(&previousConnection))) timeouts->put_ConnectionTimeout(4000);
    }
    struct Restore
    {
        IUIAutomation2* a; DWORD transaction, connection;
        ~Restore()
        {
            if (a && transaction) a->put_TransactionTimeout(transaction);
            if (a && connection) a->put_ConnectionTimeout(connection);
        }
    } restore{ timeouts.Get(), previousTimeout, previousConnection };

    ComPtr<IUIAutomationElement> rootEl;
    HRESULT hr = m->automation->ElementFromHandle(reinterpret_cast<UIA_HWND>(root), rootEl.GetAddressOf());
    if (FAILED(hr) || !rootEl)
    {
        note("no window element");
        return FAILED(hr) ? StatusFromHr(hr, root) : Status::Failed;
    }
    if (Cancelled(cancel)) return Status::Cancelled;

    // Every document of the window with the properties that identify the page, in one request. Besides the
    // tab, browsers expose side panels, frames and hidden or prerendered web views as documents, and current
    // Chromium and Edge no longer host the tab in its own child window: the first document found is not
    // necessarily the page.
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = UIA_DocumentControlTypeId;
    ComPtr<IUIAutomationCondition> cond;
    ComPtr<IUIAutomationCacheRequest> props;
    if (FAILED(m->automation->CreatePropertyCondition(UIA_ControlTypePropertyId, v, cond.GetAddressOf())) || !cond ||
        FAILED(m->automation->CreateCacheRequest(props.GetAddressOf())) || !props ||
        FAILED(props->AddProperty(UIA_BoundingRectanglePropertyId)) || FAILED(props->AddProperty(UIA_IsOffscreenPropertyId)) ||
        FAILED(props->AddProperty(UIA_ValueValuePropertyId)))
        return Status::Failed;
    ComPtr<IUIAutomationElementArray> found;
    hr = rootEl->FindAllBuildCache(TreeScope_Subtree, cond.Get(), props.Get(), found.GetAddressOf());
    int count = 0;
    if (SUCCEEDED(hr) && found) found->get_Length(&count);
    if (FAILED(hr) || count <= 0)
    {
        note(FAILED(hr) ? (IsTimeout(hr) ? "document search timed out" : "document search failed") : "no document");
        return FAILED(hr) ? StatusFromHr(hr, root) : Status::Failed;
    }
    if (Cancelled(cancel)) return Status::Cancelled;

    RECT window{};
    GetWindowRect(root, &window);
    const std::wstring wantHost = BareHost(pageHost);
    std::vector<ComPtr<IUIAutomationElement>> elements;
    std::vector<PageDocument> documents;
    const int limit = (std::min)(count, 64);
    for (int i = 0; i < limit; ++i)
    {
        ComPtr<IUIAutomationElement> el;
        if (FAILED(found->GetElement(i, el.GetAddressOf())) || !el) continue;
        PageDocument d;
        RECT r{}, inside{};
        if (SUCCEEDED(el->get_CachedBoundingRectangle(&r)) && IntersectRect(&inside, &r, &window))
            d.area = static_cast<long long>(inside.right - inside.left) * (inside.bottom - inside.top);
        BOOL offscreen = TRUE;
        d.onScreen = SUCCEEDED(el->get_CachedIsOffscreen(&offscreen)) && !offscreen && d.area > 0;
        if (!wantHost.empty())
        {
            VARIANT value;
            VariantInit(&value);
            if (SUCCEEDED(el->GetCachedPropertyValue(UIA_ValueValuePropertyId, &value)) && value.vt == VT_BSTR && value.bstrVal)
                d.hostMatch = UrlHost(std::wstring(value.bstrVal, SysStringLen(value.bstrVal))) == wantHost;
            VariantClear(&value);
        }
        elements.push_back(el);
        documents.push_back(d);
    }
    size_t onScreen = 0;
    bool siteFound = false;
    for (const PageDocument& d : documents)
    {
        onScreen += d.onScreen ? 1 : 0;
        siteFound = siteFound || (d.onScreen && d.hostMatch);
    }
    note(std::to_string(count) + (count == 1 ? " document, " : " documents, ") + std::to_string(onScreen) + " on screen" +
         (wantHost.empty() ? "" : siteFound ? ", site found" : ", site not found"));
    const std::vector<size_t> order = PageDocumentOrder(documents);
    bool timedOut = false;
    for (size_t n = 0; n < order.size() && n < 3; ++n)
    {
        const DocumentRead read = ReadDocument(elements[order[n]].Get(), m->walker.Get(), maxChars, started, cancel, text);
        if (read.source == DocumentRead::Source::Cancelled) return Status::Cancelled;
        timedOut = timedOut || read.timedOut;
        std::string step = "document " + std::to_string(n + 1) + ": ";
        if (read.source == DocumentRead::Source::Pattern) step += "text pattern";
        else step += std::string(read.hasPattern ? "empty text pattern, " : "no text pattern, ") +
                     (read.source == DocumentRead::Source::Names ? "element names" : "no element names");
        if (!text.empty()) step += ", " + std::to_string(text.size()) + " characters";
        if (read.timedOut) step += ", timed out";
        note(step);
        if (!text.empty()) return Status::Ok;
        if (GetTickCount64() - started > kWalkBudgetMs * 2) break;
    }
    return timedOut ? Status::Timeout : Status::Failed;
}
namespace
{
    struct ElementProps
    {
        CONTROLTYPEID type = 0;
        BOOL offscreen = FALSE, password = FALSE, textPattern = FALSE;
        std::wstring name;
    };

    ElementProps ReadProps(IUIAutomationElement* el, bool cached)
    {
        ElementProps p;
        BSTR name = nullptr;
        if (cached)
        {
            el->get_CachedControlType(&p.type);
            el->get_CachedIsOffscreen(&p.offscreen);
            el->get_CachedIsPassword(&p.password);
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(el->GetCachedPropertyValue(UIA_IsTextPatternAvailablePropertyId, &v)) && v.vt == VT_BOOL) p.textPattern = v.boolVal != VARIANT_FALSE;
            VariantClear(&v);
            if (SUCCEEDED(el->get_CachedName(&name)) && name) p.name.assign(name, SysStringLen(name));
        }
        else
        {
            el->get_CurrentControlType(&p.type);
            el->get_CurrentIsOffscreen(&p.offscreen);
            el->get_CurrentIsPassword(&p.password);
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(el->GetCurrentPropertyValue(UIA_IsTextPatternAvailablePropertyId, &v)) && v.vt == VT_BOOL) p.textPattern = v.boolVal != VARIANT_FALSE;
            VariantClear(&v);
            if (SUCCEEDED(el->get_CurrentName(&name)) && name) p.name.assign(name, SysStringLen(name));
        }
        if (name) SysFreeString(name);
        return p;
    }

    // App chrome and navigation: never what the window is about.
    bool SkipsSubtree(CONTROLTYPEID t)
    {
        switch (t)
        {
        case UIA_MenuBarControlTypeId: case UIA_MenuControlTypeId: case UIA_MenuItemControlTypeId:
        case UIA_ToolBarControlTypeId: case UIA_TitleBarControlTypeId: case UIA_ScrollBarControlTypeId:
        case UIA_StatusBarControlTypeId: case UIA_TreeControlTypeId: case UIA_TabControlTypeId:
        case UIA_EditControlTypeId: case UIA_ToolTipControlTypeId: case UIA_SplitButtonControlTypeId:
        case UIA_ButtonControlTypeId: case UIA_CheckBoxControlTypeId: case UIA_RadioButtonControlTypeId:
        case UIA_ComboBoxControlTypeId: case UIA_SliderControlTypeId: case UIA_SpinnerControlTypeId:
        case UIA_ProgressBarControlTypeId: case UIA_ThumbControlTypeId:
            return true;
        default:
            return false;
        }
    }

    // The text a text surface shows on screen (a terminal's visible buffer, not its scrollback). Bounded.
    std::wstring VisibleText(IUIAutomationElement* el, size_t maxChars, bool& timedOut)
    {
        std::wstring out;
        ComPtr<IUIAutomationTextPattern> pattern;
        HRESULT hr = el->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(pattern.GetAddressOf()));
        timedOut = timedOut || IsTimeout(hr);
        if (FAILED(hr) || !pattern) return out;
        ComPtr<IUIAutomationTextRangeArray> ranges;
        hr = pattern->GetVisibleRanges(ranges.GetAddressOf());
        timedOut = timedOut || IsTimeout(hr);
        int count = 0;
        if (FAILED(hr) || !ranges || FAILED(ranges->get_Length(&count))) return out;
        for (int i = 0; i < count && out.size() < maxChars; ++i)
        {
            ComPtr<IUIAutomationTextRange> range;
            if (FAILED(ranges->GetElement(i, range.GetAddressOf())) || !range) continue;
            BSTR b = nullptr;
            hr = range->GetText(static_cast<int>(maxChars - out.size()), &b);
            timedOut = timedOut || IsTimeout(hr);
            if (SUCCEEDED(hr) && b)
            {
                if (!out.empty()) out.push_back(L'\n');
                out.append(b, SysStringLen(b));
                SysFreeString(b);
            }
        }
        if (out.size() > maxChars) out.resize(maxChars);
        return HasVisibleText(out) ? out : std::wstring();
    }

    // The last maxChars characters, from a line (or word) start: an app shows its navigation first and what is open
    // after it (the conversation beside the chat list, the message beside the folder, a terminal's newest output).
    std::wstring TailOf(const std::wstring& text, size_t maxChars)
    {
        if (text.size() <= maxChars) return text;
        size_t start = text.size() - maxChars;
        const size_t line = text.find(L'\n', start);
        if (line != std::wstring::npos && line - start < 300) start = line + 1;
        else
        {
            const size_t space = text.find(L' ', start);
            if (space != std::wstring::npos && space - start < 60) start = space + 1;
        }
        if (start < text.size() && text[start] >= 0xDC00 && text[start] <= 0xDFFF) ++start;   // never half a surrogate pair
        return text.substr(start);
    }

    // A web document's main region (ARIA role "main": the open conversation or message rather than the list of
    // chats or folders beside it), when the page marks one and it says enough.
    bool ReadMainRegion(IUIAutomation* automation, IUIAutomationElement* doc, size_t maxChars, std::wstring& text, bool& timedOut)
    {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = UIA_MainLandmarkTypeId;
        ComPtr<IUIAutomationCondition> cond;
        if (FAILED(automation->CreatePropertyCondition(UIA_LandmarkTypePropertyId, v, cond.GetAddressOf())) || !cond) return false;
        ComPtr<IUIAutomationElement> main;
        HRESULT hr = doc->FindFirst(TreeScope_Descendants, cond.Get(), main.GetAddressOf());
        timedOut = timedOut || IsTimeout(hr);
        if (FAILED(hr) || !main) return false;
        BOOL offscreen = FALSE;
        if (SUCCEEDED(main->get_CurrentIsOffscreen(&offscreen)) && offscreen) return false;
        ComPtr<IUIAutomationTextPattern> pattern;
        hr = doc->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(pattern.GetAddressOf()));
        timedOut = timedOut || IsTimeout(hr);
        if (FAILED(hr) || !pattern) return false;
        ComPtr<IUIAutomationTextRange> range;
        hr = pattern->RangeFromChild(main.Get(), range.GetAddressOf());
        timedOut = timedOut || IsTimeout(hr);
        if (FAILED(hr) || !range) return false;
        BSTR b = nullptr;
        hr = range->GetText(static_cast<int>((std::min<size_t>)(maxChars, 200000)), &b);
        timedOut = timedOut || IsTimeout(hr);
        if (FAILED(hr) || !b) return false;
        std::wstring t(b, SysStringLen(b));
        SysFreeString(b);
        if (!HasVisibleText(t) || t.size() < 200) return false;
        text.swap(t);
        return true;
    }

    // Names of the visible text, list items, cells and links of a window, in tree order (bounded).
    void WalkWindowNames(IUIAutomationElement* rootEl, IUIAutomationTreeWalker* walker, IUIAutomationCacheRequest* cache,
                         size_t maxChars, ULONGLONG started, const std::atomic<bool>* cancel, std::wstring& text,
                         int& visited, bool& timedOut, bool& cancelled)
    {
        std::vector<ComPtr<IUIAutomationElement>> stack;
        auto pushChildren = [&](IUIAutomationElement* el)
        {
            std::vector<ComPtr<IUIAutomationElement>> children;
            ComPtr<IUIAutomationElement> child;
            HRESULT hr = cache ? walker->GetFirstChildElementBuildCache(el, cache, child.GetAddressOf())
                               : walker->GetFirstChildElement(el, child.GetAddressOf());
            if (FAILED(hr)) { timedOut = timedOut || IsTimeout(hr); return; }
            while (child && children.size() < static_cast<size_t>(kMaxChildren))
            {
                children.push_back(child);
                ComPtr<IUIAutomationElement> next;
                hr = cache ? walker->GetNextSiblingElementBuildCache(child.Get(), cache, next.GetAddressOf())
                           : walker->GetNextSiblingElement(child.Get(), next.GetAddressOf());
                if (FAILED(hr)) { timedOut = timedOut || IsTimeout(hr); break; }
                child = next;
            }
            for (auto it = children.rbegin(); it != children.rend(); ++it) stack.push_back(*it);
        };
        pushChildren(rootEl);
        std::wstring last;
        while (!stack.empty() && text.size() < maxChars && visited < kMaxNodes * 3)
        {
            if (Cancelled(cancel)) { cancelled = true; text.clear(); return; }
            if (GetTickCount64() - started > kWalkBudgetMs * 2) { timedOut = true; break; }
            ComPtr<IUIAutomationElement> el = stack.back();
            stack.pop_back();
            ++visited;
            const ElementProps p = ReadProps(el.Get(), cache != nullptr);
            if (p.offscreen || p.password || SkipsSubtree(p.type)) continue;
            // A text surface (a terminal's buffer): what it shows on screen. Never an edit box (SkipsSubtree).
            if (p.textPattern && (p.type == UIA_TextControlTypeId || p.type == UIA_PaneControlTypeId || p.type == UIA_CustomControlTypeId))
            {
                const std::wstring visible = VisibleText(el.Get(), maxChars - (std::min)(maxChars, text.size()), timedOut);
                if (!visible.empty())
                {
                    if (!text.empty()) text.push_back(L'\n');
                    text.append(visible);
                    last.clear();
                    continue;
                }
            }
            const bool leaf = p.type == UIA_TextControlTypeId || p.type == UIA_HyperlinkControlTypeId;
            const bool item = p.type == UIA_ListItemControlTypeId || p.type == UIA_DataItemControlTypeId ||
                              p.type == UIA_HeaderItemControlTypeId || p.type == UIA_TreeItemControlTypeId;
            if ((leaf || item) && HasVisibleText(p.name))
            {
                if (p.name != last)
                {
                    if (!text.empty()) text.push_back(L'\n');
                    text.append(p.name);
                    last = p.name;
                }
                continue;       // an item's name already says what its parts show
            }
            if (leaf) continue;
            pushChildren(el.Get());
        }
        if (text.size() > maxChars) text.resize(maxChars);
    }
}

AddressBarReader::Status AddressBarReader::ReadWindowText(HWND root, size_t maxChars, const std::atomic<bool>* cancel,
                                                          std::wstring& text, std::string* detail)
{
    text.clear();
    if (detail) detail->clear();
    if (!Ready()) return Status::Unavailable;
    if (!IsWindow(root)) return Status::NoWindow;
    const ULONGLONG started = GetTickCount64();
    auto note = [detail](const std::string& s)
    {
        if (!detail) return;
        if (!detail->empty()) detail->append(", ");
        detail->append(s);
    };
    ComPtr<IUIAutomation2> timeouts;
    DWORD previousTimeout = 0, previousConnection = 0;
    if (SUCCEEDED(m->automation.As(&timeouts)) && timeouts)
    {
        if (SUCCEEDED(timeouts->get_TransactionTimeout(&previousTimeout))) timeouts->put_TransactionTimeout(3000);
        if (SUCCEEDED(timeouts->get_ConnectionTimeout(&previousConnection))) timeouts->put_ConnectionTimeout(3000);
    }
    struct Restore
    {
        IUIAutomation2* a; DWORD transaction, connection;
        ~Restore()
        {
            if (a && transaction) a->put_TransactionTimeout(transaction);
            if (a && connection) a->put_ConnectionTimeout(connection);
        }
    } restore{ timeouts.Get(), previousTimeout, previousConnection };

    ComPtr<IUIAutomationElement> rootEl;
    HRESULT hr = m->automation->ElementFromHandle(reinterpret_cast<UIA_HWND>(root), rootEl.GetAddressOf());
    if (FAILED(hr) || !rootEl)
    {
        note("no window element");
        return FAILED(hr) ? StatusFromHr(hr, root) : Status::Failed;
    }
    if (Cancelled(cancel)) return Status::Cancelled;

    // 1. Its documents (a chat or mail app's web view, an editor): the largest on-screen one, then the next.
    bool timedOut = false;
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = UIA_DocumentControlTypeId;
    ComPtr<IUIAutomationCondition> cond;
    ComPtr<IUIAutomationCacheRequest> props;
    ComPtr<IUIAutomationElementArray> found;
    int count = 0;
    if (SUCCEEDED(m->automation->CreatePropertyCondition(UIA_ControlTypePropertyId, v, cond.GetAddressOf())) && cond &&
        SUCCEEDED(m->automation->CreateCacheRequest(props.GetAddressOf())) && props &&
        SUCCEEDED(props->AddProperty(UIA_BoundingRectanglePropertyId)) && SUCCEEDED(props->AddProperty(UIA_IsOffscreenPropertyId)))
    {
        hr = rootEl->FindAllBuildCache(TreeScope_Subtree, cond.Get(), props.Get(), found.GetAddressOf());
        timedOut = IsTimeout(hr);
        if (SUCCEEDED(hr) && found) found->get_Length(&count);
    }
    if (Cancelled(cancel)) return Status::Cancelled;
    if (count > 0)
    {
        RECT window{};
        GetWindowRect(root, &window);
        std::vector<ComPtr<IUIAutomationElement>> elements;
        std::vector<PageDocument> documents;
        for (int i = 0; i < (std::min)(count, 64); ++i)
        {
            ComPtr<IUIAutomationElement> el;
            if (FAILED(found->GetElement(i, el.GetAddressOf())) || !el) continue;
            PageDocument d;
            RECT r{}, inside{};
            if (SUCCEEDED(el->get_CachedBoundingRectangle(&r)) && IntersectRect(&inside, &r, &window))
                d.area = static_cast<long long>(inside.right - inside.left) * (inside.bottom - inside.top);
            BOOL offscreen = TRUE;
            d.onScreen = SUCCEEDED(el->get_CachedIsOffscreen(&offscreen)) && !offscreen && d.area > 0;
            elements.push_back(el);
            documents.push_back(d);
        }
        const std::vector<size_t> order = PageDocumentOrder(documents);
        note(std::to_string(count) + (count == 1 ? " document" : " documents"));
        // The main region of the largest on-screen document, when the page marks one; else what it shows on screen
        // (the end of it when there is more: an app's navigation comes first, what is open after it).
        if (!order.empty() && ReadMainRegion(m->automation.Get(), elements[order[0]].Get(), maxChars * 4, text, timedOut))
        {
            text = TailOf(text, maxChars);
            note("main region, " + std::to_string(text.size()) + " characters");
            return Status::Ok;
        }
        if (Cancelled(cancel)) return Status::Cancelled;
        if (!order.empty())
        {
            const std::wstring visible = VisibleText(elements[order[0]].Get(), maxChars * 4, timedOut);
            if (visible.size() >= 200)
            {
                text = TailOf(visible, maxChars);
                note("visible text, " + std::to_string(text.size()) + " characters");
                return Status::Ok;
            }
        }
        if (Cancelled(cancel)) return Status::Cancelled;
        for (size_t n = 0; n < order.size() && n < 2; ++n)
        {
            const DocumentRead read = ReadDocument(elements[order[n]].Get(), m->walker.Get(), maxChars, started, cancel, text);
            if (read.source == DocumentRead::Source::Cancelled) return Status::Cancelled;
            timedOut = timedOut || read.timedOut;
            if (!text.empty())
            {
                note(std::string(read.source == DocumentRead::Source::Pattern ? "text pattern" : "element names") + ", " +
                     std::to_string(text.size()) + " characters");
                return Status::Ok;
            }
        }
    }
    else note("no document");

    // 2. Otherwise the names of what the window shows.
    int visited = 0;
    bool cancelled = false;
    WalkWindowNames(rootEl.Get(), m->walker.Get(), m->textCache.Get(), maxChars, started, cancel, text, visited, timedOut, cancelled);
    if (cancelled) return Status::Cancelled;
    note(std::to_string(visited) + " elements" + (text.empty() ? ", no text" : ", " + std::to_string(text.size()) + " characters") +
         (timedOut ? ", timed out" : ""));
    if (!text.empty()) return Status::Ok;
    return timedOut ? Status::Timeout : Status::Failed;
}

void AddressBarReader::Forget(HWND root)
{
    if (!m)
        return;
    for (auto it = m->bars.begin(); it != m->bars.end(); ++it)
    {
        if (it->root == root)
        {
            m->bars.erase(it);
            return;
        }
    }
}

void AddressBarReader::ForgetDeadWindows()
{
    if (!m)
        return;
    for (auto it = m->bars.begin(); it != m->bars.end();)
    {
        if (!IsWindow(it->root))
            it = m->bars.erase(it);
        else
            ++it;
    }
}

bool AddressBarReader::IsPrivateMarkerName(const std::wstring& name)
{
    const std::wstring n = Clean(name);
    if (n.empty() || n.size() > 48)
        return false;
    for (const NameToken& t : kPrivateNames)
    {
        const std::wstring token(t.text);
        if (n == token)
            return true;
        if (!StartsWith(n, token))
            continue;
        if (t.prefix)
            return true;
        // Chromium numbers concurrent private windows: "Incognito (2)".
        const std::wstring rest = n.substr(token.size());
        if (rest.size() >= 4 && rest[0] == L' ' && rest[1] == L'(' && rest.back() == L')')
        {
            bool digits = true;
            for (size_t i = 2; i + 1 < rest.size(); ++i)
            {
                if (rest[i] < L'0' || rest[i] > L'9')
                    digits = false;
            }
            if (digits)
                return true;
        }
    }
    return false;
}

bool AddressBarReader::IsPrivateMarkerToken(const std::wstring& automationIdOrClass)
{
    if (automationIdOrClass.empty())
        return false;
    const std::wstring s = LowerCopy(automationIdOrClass);
    // "private-browsing-indicator[-with-label]" is Firefox's indicator; Firefox's customizable
    // "privatebrowsing-button" (open a private window) exists in normal windows and must not match.
    return s.find(L"incognito") != std::wstring::npos || s.find(L"inprivate") != std::wstring::npos ||
           s.find(L"private-browsing-indicator") != std::wstring::npos;
}

bool AddressBarReader::RootNameMarksPrivate(const std::wstring& windowName)
{
    const std::wstring n = Clean(windowName);
    if (n.empty())
        return false;
    if (n.find(L"[inprivate]") != std::wstring::npos)
        return true;
    for (const wchar_t* suffix : kPrivateRootSuffixes)
    {
        if (EndsWith(n, suffix))
            return true;
    }
    return false;
}
