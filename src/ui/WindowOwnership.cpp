#include "ui/WindowOwnership.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace window_ownership
{
#if defined(_WIN32)
    namespace
    {
        [[nodiscard]] HWND hwndOf(juce::Component* c)
        {
            if (c == nullptr)
            {
                return nullptr;
            }
            juce::ComponentPeer* peer = c->getPeer();
            return peer != nullptr ? static_cast<HWND>(peer->getNativeHandle()) : nullptr;
        }
    } // namespace

    bool setOwner(juce::Component& window, juce::Component* owner)
    {
        const HWND hwnd = hwndOf(&window);
        if (hwnd == nullptr || !::IsWindow(hwnd))
        {
            return false;
        }
        HWND ownerHwnd = owner != nullptr ? hwndOf(owner) : nullptr;
        if (owner != nullptr && (ownerHwnd == nullptr || !::IsWindow(ownerHwnd) || ownerHwnd == hwnd))
        {
            return false;
        }
        if (reinterpret_cast<HWND>(::GetWindowLongPtrW(hwnd, GWLP_HWNDPARENT)) != ownerHwnd)
        {
            // Owner, not parent: GWLP_HWNDPARENT on a top-level (non-WS_CHILD) window sets its owner.
            ::SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(ownerHwnd));
        }
        if (ownerHwnd != nullptr && ::IsWindowVisible(hwnd) && ::IsWindowVisible(ownerHwnd))
        {
            // Settle the order now (the owner may currently be in front): place the editor directly
            // above its owner without activating it or moving it in front of other programs.
            HWND insertAfter = ::GetWindow(ownerHwnd, GW_HWNDPREV);
            if (insertAfter == hwnd)
            {
                insertAfter = nullptr; // already directly above the owner
            }
            if (insertAfter != nullptr || ::GetWindow(hwnd, GW_HWNDNEXT) != ownerHwnd)
            {
                ::SetWindowPos(hwnd, insertAfter != nullptr ? insertAfter : HWND_TOP, 0, 0, 0, 0,
                               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
        return reinterpret_cast<HWND>(::GetWindowLongPtrW(hwnd, GWLP_HWNDPARENT)) == ownerHwnd;
    }

    void* ownerHandleOf(juce::Component& window)
    {
        const HWND hwnd = hwndOf(&window);
        return hwnd != nullptr ? reinterpret_cast<void*>(::GetWindow(hwnd, GW_OWNER)) : nullptr;
    }

    void* nativeHandleOf(juce::Component& window)
    {
        return hwndOf(&window);
    }

    bool isGloballyTopmost(juce::Component& window)
    {
        const HWND hwnd = hwndOf(&window);
        return hwnd != nullptr && (::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    }

    bool isNativeWindowVisible(juce::Component& window)
    {
        const HWND hwnd = hwndOf(&window);
        return hwnd != nullptr && ::IsWindowVisible(hwnd) != FALSE;
    }

    bool isAbove(juce::Component& upper, juce::Component& lower)
    {
        const HWND u = hwndOf(&upper);
        const HWND l = hwndOf(&lower);
        if (u == nullptr || l == nullptr)
        {
            return false;
        }
        for (HWND w = ::GetWindow(u, GW_HWNDNEXT); w != nullptr; w = ::GetWindow(w, GW_HWNDNEXT))
        {
            if (w == l)
            {
                return true;
            }
        }
        return false;
    }

    void* foregroundWindowHandle()
    {
        return ::GetForegroundWindow();
    }
#else
    bool setOwner(juce::Component&, juce::Component*) { return false; }
    void* ownerHandleOf(juce::Component&) { return nullptr; }
    void* nativeHandleOf(juce::Component&) { return nullptr; }
    bool isGloballyTopmost(juce::Component&) { return false; }
    bool isNativeWindowVisible(juce::Component& window) { return window.isVisible(); }
    bool isAbove(juce::Component&, juce::Component&) { return false; }
    void* foregroundWindowHandle() { return nullptr; }
#endif
} // namespace window_ownership
