#pragma once
#include <windows.h>
#include <winhttp.h>
#include <initializer_list>

namespace gw2_http {
// Opens a WinHTTP session routed by what the player entered in Windows' proxy settings: a setup
// script keeps Windows' own handling (WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY), a proxy server is
// used as given, and with neither the session connects directly, as the game does.
// Without an entered script the automatic type must not be used: it runs proxy discovery
// ("Automatically detect settings", ticked by default), and on a network whose discovered
// script named a proxy that did not answer, every request timed out (error 12002) although a
// direct connection worked. With a script entered, Windows still runs discovery first when
// that box is ticked.
inline HINTERNET openSession(const wchar_t *agent) {
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG entered{};
    if (!WinHttpGetIEProxyConfigForCurrentUser(&entered)) entered = {};
    const auto set = [](const wchar_t *text) { return text && *text; };
    const auto session =
        set(entered.lpszAutoConfigUrl)
            ? WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)
        : set(entered.lpszProxy)
            ? WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_NAMED_PROXY, entered.lpszProxy,
                  set(entered.lpszProxyBypass) ? entered.lpszProxyBypass : WINHTTP_NO_PROXY_BYPASS, 0)
            : WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    const auto error = GetLastError();
    for (const auto text : {entered.lpszAutoConfigUrl, entered.lpszProxy, entered.lpszProxyBypass})
        if (text) GlobalFree(text);
    SetLastError(error);
    return session;
}
} // namespace gw2_http
