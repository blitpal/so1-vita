/* Vita build only (force-included): std::call_once throws std::system_error under
   VitaSDK's libstdc++, so the decoder's one-time table setup uses a plain flag.
   Safe here: every decoder call holds one lock (runtime/at3_bridge.cpp). */
#pragma once
#ifdef __cplusplus
#include <mutex>
#include <utility>
namespace std {
struct at3_once_flag { bool done = false; };
template <class F, class... A> void at3_call_once(at3_once_flag &f, F &&fn, A &&...a) {
    if (!f.done) { f.done = true; std::forward<F>(fn)(std::forward<A>(a)...); }
}
}
#define once_flag at3_once_flag
#define call_once at3_call_once
#endif
