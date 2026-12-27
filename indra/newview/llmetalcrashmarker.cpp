/**
 * @file llmetalcrashmarker.cpp
 * @brief The record of a crash in Metal's code, for the next start
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2026, Viewer Lab contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"

#include "llmetalcrashmarker.h"

#include "llapp.h"
#include "llfile.h"

#include <atomic>
#include <cstring>
#include <mutex>

#if LL_DARWIN
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

namespace
{
// A part of the path of each image whose code counts as Metal's.
const char* const METAL_IMAGE_PARTS[] = { "/Metal.framework/", "/MetalFX.framework/", "/MetalTools.framework/",
                                          "/IOGPU.framework/", "/AGXMetal" };
// The bits of a code address in a process on macOS; a return address saved by the system's own code can carry a
// pointer-authentication signature above them.
constexpr uintptr_t ADDRESS_BITS = 0x00007FFFFFFFFFFFull;

// The code of one such image in this process, and the image's file name.
struct ImageRange
{
    uintptr_t begin;
    uintptr_t end;
    char      name[48];
};
constexpr int          MAX_IMAGES = 24;
ImageRange             sImages[MAX_IMAGES];
std::atomic<int>       sImageCount{ 0 }; // the entries the signal handler may read
std::atomic<uintptr_t> sViewerBegin{ 0 }; // the viewer's own executable's code
std::atomic<uintptr_t> sViewerEnd{ 0 };
std::mutex             sImageMutex; // image_added's; the signal handler takes no lock
char                   sMarkerPath[1024];
char                   sTestPath[1040];
bool                   sExitAfter = false;
std::atomic<bool>      sSignalSeen{ false };

// dyld calls it for each image the process has and each it loads later: the image's __TEXT segment goes into
// sImages when its path has one of METAL_IMAGE_PARTS (the GPU driver is loaded when the device is made), and into
// sViewerBegin and sViewerEnd when the image is the process's executable.
void image_added(const struct mach_header* header, intptr_t slide)
{
    Dl_info info;
    if (!header || header->magic != MH_MAGIC_64 || !dladdr(header, &info) || !info.dli_fname)
    {
        return;
    }
    const bool viewer = header->filetype == MH_EXECUTE;
    bool       metal  = false;
    for (const char* part : METAL_IMAGE_PARTS)
    {
        metal = metal || std::strstr(info.dli_fname, part);
    }
    if (!metal && !viewer)
    {
        return;
    }
    const auto* header64 = reinterpret_cast<const struct mach_header_64*>(header);
    const auto* command  = reinterpret_cast<const struct load_command*>(header64 + 1);
    for (uint32_t i = 0; i < header64->ncmds; ++i)
    {
        if (command->cmd == LC_SEGMENT_64)
        {
            const auto* segment = reinterpret_cast<const struct segment_command_64*>(command);
            if (std::strncmp(segment->segname, SEG_TEXT, sizeof(segment->segname)) == 0)
            {
                const uintptr_t begin = uintptr_t(segment->vmaddr) + uintptr_t(slide);
                const uintptr_t end   = begin + uintptr_t(segment->vmsize);
                std::lock_guard<std::mutex> lock(sImageMutex);
                if (viewer)
                {
                    sViewerEnd.store(end);
                    sViewerBegin.store(begin);
                    return;
                }
                const int count = sImageCount.load();
                if (count < MAX_IMAGES)
                {
                    ImageRange& image = sImages[count];
                    image.begin       = begin;
                    image.end         = end;
                    const char* slash = std::strrchr(info.dli_fname, '/');
                    strlcpy(image.name, slash ? slash + 1 : info.dli_fname, sizeof(image.name));
                    sImageCount.store(count + 1);
                }
                return;
            }
        }
        command = reinterpret_cast<const struct load_command*>(reinterpret_cast<const char*>(command) + command->cmdsize);
    }
}

// The image of sImages that holds the code address, or nullptr.
const ImageRange* metal_image_of(uintptr_t address)
{
    address &= ADDRESS_BITS;
    const int count = sImageCount.load();
    for (int i = 0; i < count; ++i)
    {
        if (address >= sImages[i].begin && address < sImages[i].end)
        {
            return &sImages[i];
        }
    }
    return nullptr;
}

// Whether the code address is in the viewer's own executable.
bool in_viewer(uintptr_t address)
{
    address &= ADDRESS_BITS;
    const uintptr_t begin = sViewerBegin.load();
    return begin != 0 && address >= begin && address < sViewerEnd.load();
}

// Appends text to line at length, up to size - 1 characters in all.
void append(char* line, int& length, int size, const char* text)
{
    for (; *text && length < size - 1; ++text)
    {
        line[length++] = *text;
    }
}

// Writes the line to a new file at path: open, write, close.
void write_line(const char* path, const char* line, int length)
{
    const int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file >= 0)
    {
        (void)write(file, line, size_t(length));
        close(file);
    }
}

// In the signal handler, on the thread that got the signal, once (the first fatal signal of the process). It reads
// the stack from the place the signal came at outwards: the context's program counter and link register, then the
// return addresses of the frames under it (the context's frame pointers, followed while they stay inside this
// thread's stack). The first address that is in Metal's code or in the viewer's own executable decides: Metal's, and
// the marker's line is written (open, write, close); the viewer's, and nothing is written, so a fault in the viewer's
// own code is no Metal failure even when Metal called that code (a completion handler). Addresses in other images
// (the system's libraries, the libraries the app brings) are passed over. No allocation, no lock, no log line.
void on_fatal_signal(int signum, void* context)
{
    if (sSignalSeen.exchange(true))
    {
        return;
    }
    const ImageRange* found       = nullptr; // Metal's code came first
    const ImageRange* metal_below = nullptr; // the first Metal frame anywhere on the stack (the test line)
    bool              viewer      = false;   // the viewer's own code came first
#if defined(__arm64__)
    if (context)
    {
        const ucontext_t* signal_context = static_cast<const ucontext_t*>(context);
        const auto&       state          = signal_context->uc_mcontext->__ss;
        auto look = [&](uintptr_t address)
        {
            const ImageRange* image = metal_image_of(address);
            if (image && !metal_below)
            {
                metal_below = image;
            }
            if (!found && !viewer)
            {
                found  = image;
                viewer = !image && in_viewer(address);
            }
        };
        look(uintptr_t(__darwin_arm_thread_state64_get_pc(state)));
        look(uintptr_t(__darwin_arm_thread_state64_get_lr(state)));
        // A frame record is two words: the caller's frame pointer, then the return address.
        const uintptr_t record_size  = 2 * sizeof(uintptr_t);
        const uintptr_t stack_top    = uintptr_t(pthread_get_stackaddr_np(pthread_self()));
        const uintptr_t stack_bottom = stack_top - pthread_get_stacksize_np(pthread_self());
        uintptr_t       frame        = uintptr_t(__darwin_arm_thread_state64_get_fp(state));
        for (int depth = 0; depth < 256 && !((found || viewer) && (metal_below || !sExitAfter)); ++depth)
        {
            if (stack_top < record_size || frame < stack_bottom || frame > stack_top - record_size
                || (frame & (sizeof(uintptr_t) - 1)) != 0)
            {
                break;
            }
            const uintptr_t* record = reinterpret_cast<const uintptr_t*>(frame);
            look(record[1]);
            if (record[0] <= frame)
            {
                break; // the callers' frames lie above
            }
            frame = record[0];
        }
    }
#endif
    char line[160];
    int  length = 0;
    append(line, length, sizeof(line), "signal ");
    if (signum >= 10)
    {
        line[length++] = char('0' + (signum / 10) % 10);
    }
    line[length++] = char('0' + signum % 10);
    const int head = length;
    if (found)
    {
        append(line, length, sizeof(line) - 1, " in ");
        append(line, length, sizeof(line) - 1, found->name);
        line[length++] = '\n';
        write_line(sMarkerPath, line, length);
    }
    if (sExitAfter)
    {
        // A test run's injected fault: what the look found, in a file of its own, and the process ends here.
        length = head;
        append(line, length, sizeof(line) - 1, found ? ": Metal's code first, " : viewer ? ": the viewer's own code first, "
                                                                                   : ": neither Metal's nor the viewer's code, ");
        append(line, length, sizeof(line) - 1, metal_below ? "a Metal frame on the stack: " : "no Metal frame on the stack");
        append(line, length, sizeof(line) - 1, metal_below ? metal_below->name : "");
        line[length++] = '\n';
        write_line(sTestPath, line, length);
        _exit(found ? 71 : 70);
    }
}

// SIGTRAP's own handler (LLApp's handler does not take the signal). A trap instruction of this process: the same
// look, then the signal's default action is back, so the trap the thread returns to ends the process as it would
// have. A SIGTRAP another process sent: the default action is back and the signal is raised again.
void on_trap(int signum, siginfo_t* info, void* context)
{
    if (info && info->si_code == SI_USER)
    {
        signal(SIGTRAP, SIG_DFL);
        raise(SIGTRAP);
        return;
    }
    on_fatal_signal(signum, context);
    signal(SIGTRAP, SIG_DFL);
}
} // namespace

void metal_crash_marker_watch(const std::string& path, bool exit_after)
{
    if (path.empty() || path.size() >= sizeof(sMarkerPath) || sMarkerPath[0])
    {
        return;
    }
    strlcpy(sMarkerPath, path.c_str(), sizeof(sMarkerPath));
    strlcpy(sTestPath, (path + ".test").c_str(), sizeof(sTestPath));
    sExitAfter = exit_after;
    _dyld_register_func_for_add_image(&image_added);
    LLApp::setFatalSignalHook(&on_fatal_signal);
    struct sigaction action;
    action.sa_sigaction = &on_trap;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGTRAP, &action, nullptr);
}

#else // !LL_DARWIN

void metal_crash_marker_watch(const std::string&, bool)
{
}

#endif // LL_DARWIN

std::string metal_crash_marker_read(const std::string& path)
{
    std::string line;
    llifstream  file(path.c_str());
    if (!file.is_open())
    {
        return line;
    }
    std::getline(file, line);
    return line.empty() ? std::string("no detail") : line;
}

void metal_crash_marker_remove(const std::string& path)
{
    if (LLFile::isfile(path))
    {
        LLFile::remove(path);
    }
}
