// Child-exit notification fd (Linux >= 5.3).
//
// A pidfd becomes READABLE the moment the process exits, so a wait loop can
// be woken BY THE EXIT instead of polling or sleeping to a deadline. This
// is what keeps a shell command from parking the caller for the whole
// timeout after the child has already exited: the capture pipes reach EOF
// (the child's fds close in exit_files()) a moment BEFORE the process
// becomes reapable, and a loop that waits on the pipes alone has nothing
// left to watch at that point.
//
// The reference design (deepseek-harness packages/subprocess spawn.ts)
// keeps process EXIT and pipe DRAIN as two independent promises and settles
// on EITHER, with a grace timer as the backstop — never a sleep to the
// deadline. A pidfd is the event-driven form of that separation.
//
// Thread-safety: pure syscall wrapper, no shared state.
#ifndef NEXUS_CHILD_EXIT_FD_H
#define NEXUS_CHILD_EXIT_FD_H

#include <sys/types.h>

#ifdef __linux__
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace nexus {

/// Open a notification fd for `pid` that becomes readable when the process
/// exits. Returns -1 when the kernel lacks pidfd_open (pre-5.3) or the pid
/// is already gone; the caller then falls back to bounded polling.
inline int openChildExitFd(pid_t pid) {
#ifdef __linux__
#ifdef __NR_pidfd_open
  constexpr long kSysPidfdOpen = __NR_pidfd_open;
#else
  constexpr long kSysPidfdOpen = 434;  // asm-generic (x86-64, arm64)
#endif
  long fd = syscall(kSysPidfdOpen, pid, 0);
  if (fd < 0) return -1;
  int rfd = static_cast<int>(fd);
  int flags = fcntl(rfd, F_GETFD, 0);
  if (flags >= 0) fcntl(rfd, F_SETFD, flags | FD_CLOEXEC);
  return rfd;
#else
  (void)pid;
  return -1;
#endif
}

}  // namespace nexus

#endif  // NEXUS_CHILD_EXIT_FD_H
