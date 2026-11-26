#include <Geode/Geode.hpp>
#include <Geode/utils/string.hpp>
#include "../include/IMEExtension.hpp"

#include <cwchar>
#include <vector>

using namespace geode::prelude;
using namespace ime;

class IMEExtensionDispatcher::Impl {
public:
    std::unordered_set<IMEExtensionDelegate*> m_delegates;

    Impl() = default;
    ~Impl() = default;

    // A delegate may be destroyed (or a new one created) from inside one of its
    // own callbacks, so iterate over a snapshot and re-check membership.
    template <class F>
    void forEachDelegate(F&& callback) {
        std::vector<IMEExtensionDelegate*> snapshot(m_delegates.begin(), m_delegates.end());
        for (auto* delegate : snapshot) {
            if (m_delegates.contains(delegate)) {
                callback(delegate);
            }
        }
    }

    void notifyCandidateList(std::vector<std::u32string> const& candidates, size_t currentCandidate) {
        forEachDelegate([&](IMEExtensionDelegate* delegate) {
            delegate->candidateList(candidates, currentCandidate);
        });
    }

    void notifyComposition(std::u32string const& compositionString) {
        forEachDelegate([&](IMEExtensionDelegate* delegate) {
            delegate->composition(compositionString);
        });
    }
};

class ime::IMEExtensionDispatcherImpl {
public:
    static IMEExtensionDispatcher::Impl* get() {
        return IMEExtensionDispatcher::get()->m_impl.get();
    }
};

IMEExtensionDispatcher* IMEExtensionDispatcher::get() {
    // Intentionally leaked: delegates (cocos nodes) can be destroyed during
    // shutdown, after a normal function-local static would already be gone.
    static auto* instance = new IMEExtensionDispatcher();
    return instance;
}

IMEExtensionDispatcher::IMEExtensionDispatcher() : m_impl(std::make_unique<Impl>()) {}
IMEExtensionDispatcher::~IMEExtensionDispatcher() = default;

void IMEExtensionDispatcher::addDelegate(IMEExtensionDelegate* delegate) {
    m_impl->m_delegates.insert(delegate);
}
void IMEExtensionDispatcher::removeDelegate(IMEExtensionDelegate* delegate) {
    m_impl->m_delegates.erase(delegate);
}

IMEExtensionDelegate::IMEExtensionDelegate() {
    IMEExtensionDispatcher::get()->addDelegate(this);
}

IMEExtensionDelegate::~IMEExtensionDelegate() {
    IMEExtensionDispatcher::get()->removeDelegate(this);
}

// The IME bridge itself is only implemented on Windows. On the other platforms
// the dispatcher above still exists (so dependent mods link and run), it just
// never receives any composition / candidate events.
#ifdef GEODE_IS_WINDOWS

#include <Geode/cocos/robtop/glfw/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#define GLFW_EXPOSE_NATIVE_WGL
#include <Geode/cocos/robtop/glfw/glfw3native.h>

namespace {
    HWND g_hookedWindow = nullptr;
    WNDPROC g_origWindowProc = nullptr;
    bool g_windowIsUnicode = true;

    std::u32string toUtf32(std::wstring const& wide) {
        return string::utf8ToUtf32(string::wideToUtf8(wide)).unwrapOrDefault();
    }

    // ImmGetCompositionStringW returns a signed byte count, negative on error.
    std::wstring readImeString(HIMC himc, DWORD type) {
        LONG bytes = ImmGetCompositionStringW(himc, type, nullptr, 0);
        if (bytes <= 0) {
            return {};
        }
        std::wstring out(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
        LONG got = ImmGetCompositionStringW(himc, type, out.data(), static_cast<DWORD>(bytes));
        if (got <= 0) {
            return {};
        }
        out.resize(static_cast<size_t>(got) / sizeof(wchar_t));
        return out;
    }

    void updateCandidateList(HIMC himc) {
        DWORD size = ImmGetCandidateListW(himc, 0, nullptr, 0);
        if (size < sizeof(CANDIDATELIST)) {
            return;
        }

        std::vector<std::byte> buffer(size);
        auto* list = reinterpret_cast<CANDIDATELIST*>(buffer.data());
        if (ImmGetCandidateListW(himc, 0, list, size) == 0) {
            return;
        }

        // make sure the offset table fits in the buffer before reading it
        size_t const tableEnd = offsetof(CANDIDATELIST, dwOffset) + static_cast<size_t>(list->dwCount) * sizeof(DWORD);
        if (tableEnd > size) {
            return;
        }

        std::vector<std::u32string> candidates;
        candidates.reserve(list->dwCount);
        for (DWORD i = 0; i < list->dwCount; ++i) {
            DWORD const offset = list->dwOffset[i];
            if (offset >= size) {
                break;
            }
            auto const* str = reinterpret_cast<wchar_t const*>(buffer.data() + offset);
            size_t const maxChars = (size - offset) / sizeof(wchar_t);
            candidates.push_back(toUtf32(std::wstring(str, wcsnlen(str, maxChars))));
        }

        IMEExtensionDispatcherImpl::get()->notifyCandidateList(candidates, list->dwSelection);
    }

    LRESULT callOriginal(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (!g_origWindowProc) {
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        return g_windowIsUnicode
            ? CallWindowProcW(g_origWindowProc, hwnd, msg, wparam, lparam)
            : CallWindowProcA(g_origWindowProc, hwnd, msg, wparam, lparam);
    }

    LRESULT CALLBACK hookedWindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case WM_IME_STARTCOMPOSITION:
                return 0;

            case WM_IME_ENDCOMPOSITION:
                IMEExtensionDispatcherImpl::get()->notifyComposition(U"");
                return 0;

            case WM_IME_COMPOSITION: {
                HIMC himc = ImmGetContext(hwnd);
                if (!himc) {
                    return 0;
                }

                // A single message can carry both a committed result and a new
                // composition string, so handle each independently.
                if (lparam & GCS_RESULTSTR) {
                    auto result = readImeString(himc, GCS_RESULTSTR);
                    if (!result.empty()) {
                        auto utf8 = string::wideToUtf8(result);
                        CCIMEDispatcher::sharedDispatcher()->dispatchInsertText(
                            utf8.c_str(), static_cast<int>(utf8.size()), enumKeyCodes::KEY_Unknown
                        );
                    }
                }

                if (lparam & GCS_COMPSTR) {
                    auto comp = readImeString(himc, GCS_COMPSTR);
                    IMEExtensionDispatcherImpl::get()->notifyComposition(toUtf32(comp));
                }
                else if (lparam == 0 || (lparam & GCS_RESULTSTR)) {
                    // composition was cancelled or fully committed
                    IMEExtensionDispatcherImpl::get()->notifyComposition(U"");
                }

                ImmReleaseContext(hwnd, himc);
                return 0;
            }

            case WM_IME_NOTIFY:
                switch (wparam) {
                    case IMN_CLOSECANDIDATE:
                        IMEExtensionDispatcherImpl::get()->notifyCandidateList({}, 0);
                        return 0;

                    case IMN_SETCANDIDATEPOS:
                    case IMN_CHANGECANDIDATE:
                    case IMN_OPENCANDIDATE: {
                        if (HIMC himc = ImmGetContext(hwnd)) {
                            updateCandidateList(himc);
                            ImmReleaseContext(hwnd, himc);
                        }
                        return 0;
                    }

                    default:
                        break;
                }
                break;

            case WM_NCDESTROY: {
                // The window is going away (e.g. fullscreen toggle recreates it):
                // forget it so the hook can be installed again on the new one.
                LRESULT result = callOriginal(hwnd, msg, wparam, lparam);
                if (hwnd == g_hookedWindow) {
                    g_hookedWindow = nullptr;
                    g_origWindowProc = nullptr;
                }
                return result;
            }

            default:
                break;
        }
        return callOriginal(hwnd, msg, wparam, lparam);
    }

    // Idempotent: safe to call again after the window or GL context is recreated.
    void installWindowHook() {
        HWND hwnd = WindowFromDC(wglGetCurrentDC());
        if (!hwnd) {
            log::warn("IME Input: no game window available yet, skipping hook");
            return;
        }
        if (hwnd == g_hookedWindow) {
            return;
        }

        bool const unicode = IsWindowUnicode(hwnd) != FALSE;
        auto const current = unicode
            ? GetWindowLongPtrW(hwnd, GWLP_WNDPROC)
            : GetWindowLongPtrA(hwnd, GWLP_WNDPROC);
        if (current == reinterpret_cast<LONG_PTR>(&hookedWindowProc)) {
            return;
        }

        auto const previous = unicode
            ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&hookedWindowProc))
            : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&hookedWindowProc));
        if (!previous) {
            log::error("IME Input: failed to hook the window procedure (error {})", GetLastError());
            return;
        }

        g_origWindowProc = reinterpret_cast<WNDPROC>(previous);
        g_windowIsUnicode = unicode;
        g_hookedWindow = hwnd;
        log::debug("IME Input: window procedure hooked");
    }
}

#include <Geode/modify/CCEGLView.hpp>
class $modify(IMEEGLView, CCEGLView) {
    $override
    void onGLFWCharCallback(GLFWwindow* window, unsigned int codepoint) {
        // ASCII goes through the regular game path
        if (codepoint < 0x80) {
            CCEGLView::onGLFWCharCallback(window, codepoint);
            return;
        }

        auto const u32char = static_cast<char32_t>(codepoint);
        auto utf8 = string::utf32ToUtf8(std::u32string_view(&u32char, 1));
        if (utf8.isOk()) {
            auto text = utf8.unwrap();
            CCIMEDispatcher::sharedDispatcher()->dispatchInsertText(
                text.c_str(), static_cast<int>(text.size()), enumKeyCodes::KEY_Unknown
            );
        }
    }
};

$on_mod(Loaded) {
    // The window only exists once the game has started its main loop
    Loader::get()->queueInMainThread([] {
        installWindowHook();
    });
}

$on_game(TexturesLoaded) {
    // Fires again after fullscreen / windowed switches, which can recreate the window
    installWindowHook();
}

#endif
