// A title may relaunch itself between the front end and a level (a quick reboot on the Xbox, a new process here).
// The old instance keeps its window up in kernel::Relaunch until this one has presented its first frames, so the
// kept picture stays on screen through the switch. Here the window is created hidden and opens at that point.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#endif

#include <atomic>

#include "app/app.h"
#include "core/log.h"
// #include "kernel/kernel.h"

namespace app {

    namespace {
        #ifdef _WIN32
        HANDLE g_ready = nullptr;
        #else
        int g_ready = -1;  // the write end of the pipe the previous instance waits on (kernel::Relaunch)
        #endif
        std::atomic<bool> g_handing{false};
    }  // namespace

    bool StartHandover() {
        #ifdef _WIN32
            g_ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, kernel::HandoverEvent(GetCurrentProcessId()).c_str());
            g_handing = g_ready != nullptr;
        #else
            if (const char* v = std::getenv("RECOMP_HANDOVER_FD")) {
                char* end = nullptr;
                long fd = std::strtol(v, &end, 10);
                // the number must be an open descriptor of ours, else the variable is left over from somewhere else
                if (end != v && *end == '\0' && fd > 2 && fcntl(int(fd), F_GETFD) != -1) {
                    // programs this one starts must not keep the pipe open, or the previous instance would not see it close
                    fcntl(int(fd), F_SETFD, FD_CLOEXEC);
                    g_ready = int(fd);
                }
                unsetenv("RECOMP_HANDOVER_FD");
            }
            g_handing = g_ready != -1;
        #endif
            if (g_handing) LOGI("handover: the previous instance waits for the first frames");
            return g_handing;
    }

    bool HandingOver() { return g_handing; }

    void FinishHandover() {
        if (!g_handing.exchange(false)) return;
        OpenGameWindow(false);
        #ifdef _WIN32
            SetEvent(g_ready);
            CloseHandle(g_ready);
        #else
        ssize_t n;
        do {
            n = write(g_ready, "1", 1);
        } while (n < 0 && errno == EINTR);
        close(g_ready);
        g_ready = -1;
        #endif
    }

}  // namespace app
