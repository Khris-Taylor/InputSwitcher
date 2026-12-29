#pragma once

#include <util/base.h>

#include <exception>
#include <utility>

namespace obs_inputswitcher {

template<typename Fn>
inline void safeInvoke(const char *ctx, Fn &&fn) noexcept
{
    try {
        std::forward<Fn>(fn)();
    } catch (const std::exception &e) {
        blog(LOG_ERROR, "[InputSwitcher] Exception in %s: %s",
             ctx ? ctx : "callback", e.what());
    } catch (...) {
        blog(LOG_ERROR, "[InputSwitcher] Unknown exception in %s",
             ctx ? ctx : "callback");
    }
}

template<typename Ret, typename Fn>
inline Ret safeInvokeRet(const char *ctx, Ret fallback, Fn &&fn) noexcept
{
    try {
        return std::forward<Fn>(fn)();
    } catch (const std::exception &e) {
        blog(LOG_ERROR, "[InputSwitcher] Exception in %s: %s",
             ctx ? ctx : "callback", e.what());
    } catch (...) {
        blog(LOG_ERROR, "[InputSwitcher] Unknown exception in %s",
             ctx ? ctx : "callback");
    }
    return fallback;
}

// Real-time audio / lock-free callback variants: swallow exceptions without logging/allocating
template<typename Fn>
inline void safeInvokeNoLog(Fn &&fn) noexcept
{
    try {
        std::forward<Fn>(fn)();
    } catch (...) {
    }
}

template<typename Ret, typename Fn>
inline Ret safeInvokeRetNoLog(Ret fallback, Fn &&fn) noexcept
{
    try {
        return std::forward<Fn>(fn)();
    } catch (...) {
    }
    return fallback;
}

} // namespace obs_inputswitcher
