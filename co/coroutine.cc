// Copyright 2023-2026 David Allison
// All Rights Reserved
// See LICENSE file for licensing information.

#include "co/coroutine.h"
#include "co/detect_sanitizers.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <mutex>

#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define CO_MAP_ANON MAP_ANON
#else
#define CO_MAP_ANON MAP_ANONYMOUS
#endif

#include "bitset.h"

#if defined(__APPLE__)
#include <sys/time.h>
#include <sys/types.h>
#endif

#if CO_EVENT_MODE == CO_EVENT_KQUEUE || CO_TIMER_MODE == CO_TIMER_EVENT
#include <sys/event.h>
#endif

#if CO_EVENT_MODE == CO_EVENT_EVENTFD
#include <sys/eventfd.h>
#endif

#if CO_TIMER_MODE == CO_TIMER_TIMERFD
#include <sys/timerfd.h>
#endif

#if CO_TIMER_MODE == CO_TIMER_POSIX
#include <signal.h>
#include <time.h>
#include <limits.h>  // For PIPE_BUF
#endif

#if CO_HAVE_VALGRIND
#include <valgrind/valgrind.h>
#endif

constexpr bool kCoDebug = false;

// Tell ThreadSanitizer that we are about to switch to the given fiber.  Must
// be called immediately before the actual context switch instruction (longjmp,
// setcontext, ...) so that subsequent code is attributed to the new fiber and
// the appropriate happens-before relation between fibers is established.  See
// https://github.com/llvm/llvm-project/blob/main/compiler-rt/include/sanitizer/tsan_interface.h
#if defined(CO_THREAD_SANITIZER)
#define CO_TSAN_SWITCH_TO_FIBER(fiber)                                         \
  do {                                                                         \
    if ((fiber) != nullptr) {                                                  \
      __tsan_switch_to_fiber((fiber), 0);                                      \
    }                                                                          \
  } while (0)
#else
#define CO_TSAN_SWITCH_TO_FIBER(fiber) ((void)0)
#endif

#if CO_CTX_MODE == CO_CTX_SETJMP
#define SETCONTEXT(ctx) __real_longjmp(ctx, 1)
#define GETCONTEXT(ctx) setjmp(ctx)
#define SWAPCONTEXT(from, to)                                                  \
  do {                                                                         \
    CO_TSAN_SWITCH_TO_FIBER(scheduler_.tsan_fiber_);                           \
    if (setjmp(from) == 0) {                                                   \
      __real_longjmp(to, 1);                                                   \
    }                                                                          \
  } while (0)
#elif CO_CTX_MODE == CO_CTX_UCONTEXT
#define SETCONTEXT(ctx) setcontext(&ctx)
#define GETCONTEXT(ctx) getcontext(&ctx)
#define SWAPCONTEXT(from, to)                                                  \
  do {                                                                         \
    CO_TSAN_SWITCH_TO_FIBER(scheduler_.tsan_fiber_);                           \
    swapcontext(&from, &to);                                                   \
  } while (0)
#else
#define SETCONTEXT(ctx) CoroutineSetContext(&ctx)
#define GETCONTEXT(ctx) CoroutineGetContext(&ctx)
// For ASAN we need to tell it when we are switching stacks.
// See https://github.com/google/sanitizers/issues/189
// for details.
#if defined(CO_ADDRESS_SANITIZER)
#define SWAPCONTEXT(from, to)                                                  \
  do {                                                                         \
    __sanitizer_finish_switch_fiber(scheduler_.fake_stack_, nullptr, nullptr); \
    CO_TSAN_SWITCH_TO_FIBER(scheduler_.tsan_fiber_);                           \
    CoroutineSwapContext(&from, &to);                                          \
    __sanitizer_start_switch_fiber(&scheduler_.fake_stack_, stack_.data(),     \
                                   stack_.size());                             \
  } while (0)
#else
#define SWAPCONTEXT(from, to)                                                  \
  do {                                                                         \
    CO_TSAN_SWITCH_TO_FIBER(scheduler_.tsan_fiber_);                           \
    CoroutineSwapContext(&from, &to);                                          \
  } while (0)
#endif

#endif

namespace co {

namespace {

#if CO_POLL_MODE != CO_POLL_EPOLL
short PollEventsFromMask(uint32_t event_mask) {
  if (event_mask > static_cast<uint32_t>(std::numeric_limits<short>::max())) {
    abort();
  }
  return static_cast<short>(event_mask);
}
#endif // CO_POLL_MODE != CO_POLL_EPOLL

bool PollNfdsFromSize(size_t count, nfds_t *nfds) {
  if (count > static_cast<size_t>(std::numeric_limits<nfds_t>::max())) {
    return false;
  }
  *nfds = static_cast<nfds_t>(count);
  return true;
}

bool FdToBitIndex(int fd, std::uint32_t *bit_index) {
  if (fd < 0) {
    return false;
  }
  *bit_index = static_cast<std::uint32_t>(fd);
  return true;
}

} // namespace

struct AbortException {};

#if CO_EVENT_MODE == CO_EVENT_PIPE
namespace {

// Allocate a non-blocking pipe pair, returning {read_fd, write_fd} or
// {-1, -1} on failure.  Used as the portable fallback for EventFd.
std::pair<int, int> MakeNonBlockingPipe() {
  int pipefd[2];
  if (::pipe(pipefd) == -1) {
    return {-1, -1};
  }
  for (int i = 0; i < 2; ++i) {
    int flags = fcntl(pipefd[i], F_GETFL, 0);
    if (flags != -1) {
      (void)fcntl(pipefd[i], F_SETFL, flags | O_NONBLOCK);
    }
  }
  return {pipefd[0], pipefd[1]};
}

} // namespace
#endif

EventFd EventFd::Create() {
  EventFd e;
#if CO_EVENT_MODE == CO_EVENT_KQUEUE
  int fd = kqueue();
  if (fd == -1) {
    return e;
  }
  e.poll_fd = fd;
  e.trigger_fd = fd;
#elif CO_EVENT_MODE == CO_EVENT_EVENTFD
  // Children exec'd by the application do not use this fd.
  int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd == -1) {
    return e;
  }
  e.poll_fd = fd;
  e.trigger_fd = fd;
#elif CO_EVENT_MODE == CO_EVENT_PIPE
  auto pipefd = MakeNonBlockingPipe();
  if (pipefd.first == -1) {
    return e;
  }
  e.poll_fd = pipefd.first;
  e.trigger_fd = pipefd.second;
#else
#error "Unknown CO_EVENT_MODE"
#endif
  return e;
}

EventFd EventFd::CreateAbort() {
  EventFd e;
#if CO_EVENT_MODE == CO_EVENT_KQUEUE
  int kq = kqueue();
  if (kq == -1) {
    return e;
  }
  // Pre-register the EVFILT_USER filter so that Trigger() can fire it.
  struct kevent ev;
  EV_SET(&ev, 1, EVFILT_USER, EV_ADD, NOTE_ABSOLUTE, 0, 0);
  kevent(kq, &ev, 1, NULL, 0, NULL);
  e.poll_fd = kq;
  e.trigger_fd = kq;
#elif CO_EVENT_MODE == CO_EVENT_EVENTFD
  int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (fd == -1) {
    return e;
  }
  e.poll_fd = fd;
  e.trigger_fd = fd;
#elif CO_EVENT_MODE == CO_EVENT_PIPE
  auto pipefd = MakeNonBlockingPipe();
  if (pipefd.first == -1) {
    return e;
  }
  e.poll_fd = pipefd.first;
  e.trigger_fd = pipefd.second;
#else
#error "Unknown CO_EVENT_MODE"
#endif
  return e;
}

void EventFd::Trigger() const {
  if (trigger_fd == -1) {
    return;
  }
#if CO_EVENT_MODE == CO_EVENT_KQUEUE
  struct kevent e;
  EV_SET(&e, 1, EVFILT_USER, EV_ADD, NOTE_TRIGGER, 0, nullptr);
  kevent(trigger_fd, &e, 1, 0, 0, 0);
#elif CO_EVENT_MODE == CO_EVENT_EVENTFD
  int64_t val = 1;
  (void)write(trigger_fd, &val, 8);
#elif CO_EVENT_MODE == CO_EVENT_PIPE
  char ch = 'x';
  (void)write(trigger_fd, &ch, 1);
#else
#error "Unknown CO_EVENT_MODE"
#endif
}

void EventFd::Clear() const {
  if (poll_fd == -1) {
    return;
  }
#if CO_EVENT_MODE == CO_EVENT_KQUEUE
  struct kevent e;
  EV_SET(&e, 1, EVFILT_USER, EV_DELETE, NOTE_TRIGGER, 0, nullptr);
  kevent(poll_fd, &e, 1, nullptr, 0, 0);
#elif CO_EVENT_MODE == CO_EVENT_EVENTFD
  int64_t val;
  (void)read(poll_fd, &val, 8);
#elif CO_EVENT_MODE == CO_EVENT_PIPE
  // Drain the read end of the pipe.
  char buf[64];
  while (::read(poll_fd, buf, sizeof(buf)) > 0) {
  }
#else
#error "Unknown CO_EVENT_MODE"
#endif
}

void EventFd::Close() {
  if (trigger_fd != -1 && trigger_fd != poll_fd) {
    ::close(trigger_fd);
  }
  if (poll_fd != -1) {
    ::close(poll_fd);
  }
  poll_fd = -1;
  trigger_fd = -1;
}

#if CO_CTX_MODE == CO_CTX_SETJMP
extern "C" {
// Linux, when building optimized ever-so-helpfully replaces
// longjmp with longjmp_chk unless _FORTIFY_SOURCE is not defined.
// We are using longjmp for context switches so the checks done
// by longjmp_chk break everything.  We could force the undef
// of _FORTIFY_SOURCE but that seems fragile.  It's better to
// stay out of the compiler's way and just call the function we
// really want directly to avoid any shenanigans.
void __real_longjmp(jmp_buf, int);
}
#endif

// Apple puts an underscore prefix for all external symbols.
#if defined(__APPLE__)
#define STRSYM(name) #name
#define SYM(name) STRSYM(_##name)
#else
#define SYM(name) #name
#endif

// Define __real_longjmp as a simple relay function that jumps
// to the real longjmp function.
// clang-format off
#if defined(__aarch64__)
asm(
  SYM(__real_longjmp) ":\n"
  "b " SYM(longjmp) "\n");
#elif defined(__arm__)
asm(
  SYM(__real_longjmp) ":\n"
  "b " SYM(longjmp) "\n");
#elif defined(__riscv)
asm(
  SYM(__real_longjmp) ":\n"
  "tail " SYM(longjmp) "\n");
#elif defined(__x86_64__)
asm(
  SYM(__real_longjmp) ":\n"
  "jmp " SYM(longjmp) "\n");
#elif defined(__i386__)
asm(
  SYM(__real_longjmp) ":\n"
  "jmp " SYM(longjmp) "\n");
#else
#error "Unsupported architecture"
#endif
// clang-format on

namespace {

size_t GetSystemPageSize() {
  const long ps = ::sysconf(_SC_PAGESIZE);
  if (ps <= 0) {
    return 4096;
  }
  return static_cast<size_t>(ps);
}

} // namespace

CoroutineStack::~CoroutineStack() { Release(); }

void CoroutineStack::Release() {
  if (mapping_ != nullptr) {
    ::munmap(mapping_, mapping_size_);
    mapping_ = nullptr;
    mapping_size_ = 0;
  }
  heap_stack_.clear();
  guard_page_ = nullptr;
  guard_size_ = 0;
  data_ = nullptr;
  size_ = 0;
}

void CoroutineStack::Allocate(size_t size, bool guard_page) {
  Release();

  if (!guard_page) {
    heap_stack_.resize(size);
    data_ = heap_stack_.data();
    size_ = heap_stack_.size();
    return;
  }

  const size_t page_size = GetSystemPageSize();
  const size_t guard_size = page_size;

  size_t usable_size = size;
  if (usable_size == 0) {
    usable_size = page_size;
  } else {
    const size_t rem = usable_size % page_size;
    if (rem != 0) {
      const size_t pad = page_size - rem;
      if (usable_size > std::numeric_limits<size_t>::max() - pad) {
        fprintf(stderr, "Coroutine stack size overflow: %zu\n", size);
        abort();
      }
      usable_size += pad;
    }
  }

  if (usable_size > std::numeric_limits<size_t>::max() - guard_size) {
    fprintf(stderr, "Coroutine stack size overflow: %zu\n", size);
    abort();
  }
  const size_t total_size = guard_size + usable_size;

  // Map the entire region PROT_NONE first so the guard page is never
  // readable or writable, then enable read/write on the usable stack above it.
  void *mapping = ::mmap(nullptr, total_size, PROT_NONE,
                         MAP_PRIVATE | CO_MAP_ANON, -1, 0);
  if (mapping == MAP_FAILED) {
    fprintf(stderr, "Failed to mmap coroutine stack (%zu bytes): %s\n",
            total_size, strerror(errno));
    abort();
  }

  char *stack_base = static_cast<char *>(mapping) + guard_size;
  if (::mprotect(stack_base, usable_size, PROT_READ | PROT_WRITE) != 0) {
    const int saved_errno = errno;
    ::munmap(mapping, total_size);
    fprintf(stderr, "Failed to mprotect coroutine stack (%zu bytes): %s\n",
            usable_size, strerror(saved_errno));
    abort();
  }

  mapping_ = mapping;
  mapping_size_ = total_size;
  guard_page_ = mapping;
  guard_size_ = guard_size;
  data_ = stack_base;
  size_ = usable_size;
}

Coroutine::Coroutine(CoroutineScheduler &parent, CoroutineFunction functor,
                     std::string name, int interrupt_fd, bool autostart,
                     size_t stack_size, void *user_data, bool guard_page)
    : Coroutine(parent,
                [functor = std::move(functor)](const Coroutine &c) {
                  functor(const_cast<Coroutine *>(&c));
                },
                std::move(name), interrupt_fd, autostart, stack_size, user_data,
                guard_page) {}

Coroutine::Coroutine(CoroutineScheduler &parent,
                     std::function<void()> functor, std::string name,
                     int interrupt_fd, bool autostart, size_t stack_size,
                     void *user_data, bool guard_page)
    : Coroutine(
          parent,
          [functor = std::move(functor)](const Coroutine &) { functor(); },
          std::move(name), interrupt_fd, autostart, stack_size, user_data,
          guard_page) {}

Coroutine::Coroutine(CoroutineScheduler &parent,
                     CoroutineFunctionRef functor, std::string name,
                     int interrupt_fd, bool autostart, size_t stack_size,
                     void *user_data, bool guard_page)
    : scheduler_(parent), function_(std::move(functor)),
      interrupt_fd_(dup(interrupt_fd)), interrupt_fd_owned_(true),
      user_data_(user_data) {
  id_ = scheduler_.AllocateId();
  if (name.empty()) {
    char buf[256];
    snprintf(buf, sizeof(buf), "co-%d", id_);
    name_ = buf;
  } else {
    name_ = std::move(name);
  }

  if (stack_size == 0) {
    stack_size = kCoDefaultStackSize;
  }
  const bool use_guard_page = guard_page || scheduler_.GuardPagesEnabled();
  stack_.Allocate(stack_size, use_guard_page);

#if CO_CTX_MODE == CO_CTX_UCONTEXT
  getcontext(&resume_);
  resume_.uc_stack.ss_sp = stack_.data();
  resume_.uc_stack.ss_size = stack_.size();
  resume_.uc_link = &exit_;
  void (*func)(void) = reinterpret_cast<void (*)(void)>(__co_Invoke);
  makecontext(&resume_, func, 1, this);
#elif CO_CTX_MODE == CO_CTX_CUSTOM
  CoroutineGetContext(&resume_);
  resume_.stack = stack_.data();
  resume_.stack_size = stack_.size();
  resume_.next = &exit_;
  void (*func)(void *) = reinterpret_cast<void (*)(void *)>(__co_Invoke);
  CoroutineMakeContext(&resume_, func, this);
#endif

#if CO_HAVE_VALGRIND
  // Inform Valgrind about the new stack.
  valgrind_stack_id_ = VALGRIND_STACK_REGISTER(
      stack_.data(), static_cast<char *>(stack_.data()) + stack_.size());
#endif

#if defined(CO_THREAD_SANITIZER)
  // Create a TSan fiber for this coroutine.  TSan will use it to attribute
  // memory operations and synchronization to the right logical thread when we
  // call __tsan_switch_to_fiber on every context switch.
  tsan_fiber_ = __tsan_create_fiber(0);
  if (tsan_fiber_ != nullptr) {
    __tsan_set_fiber_name(tsan_fiber_, name_.c_str());
  }
#endif

  event_fd_ = EventFd::Create();
  if (!event_fd_.IsValid()) {
    fprintf(stderr, "Failed to allocate event fd: %s\n", strerror(errno));
    abort();
  }
#if CO_POLL_MODE == CO_POLL_EPOLL
  yield_fd_ = YieldedCoroutine(this, event_fd_.poll_fd, EPOLLIN);
#endif

  // Might as well take the hit for allocating the pollfd vector when the
  // coroutine is created rather than delay it until the first wait.  It's
  // unlikely there will be more than 2 fds to wait for, plus possibly a
  // timeout.  If that's untrue we will just expand the vector when the wait is
  // done.
  wait_fds_.reserve(3);
  scheduler_.AddCoroutine(this);
  if (autostart) {
    Start();
  }
}

Coroutine::~Coroutine() {
  event_fd_.Close();
  abort_fd_.Close();
  if (interrupt_fd_owned_ && interrupt_fd_ >= 0) {
    ::close(interrupt_fd_);
    interrupt_fd_ = -1;
  }
#if CO_TIMER_MODE == CO_TIMER_POSIX
  CleanupPosixTimer();
#endif
#if CO_HAVE_VALGRIND
  if (valgrind_stack_id_ != -1) {
    VALGRIND_STACK_DEREGISTER(valgrind_stack_id_);
  }
#endif
#if defined(CO_THREAD_SANITIZER)
  if (tsan_fiber_ != nullptr) {
    __tsan_destroy_fiber(tsan_fiber_);
    tsan_fiber_ = nullptr;
  }
#endif
}

const char *Coroutine::StateName(State state) {
  switch (state) {
  case State::kCoDead:
    return "dead";
  case State::kCoNew:
    return "new";
  case State::kCoReady:
    return "ready";
  case State::kCoRunning:
    return "running";
  case State::kCoWaiting:
    return "waiting";
  case State::kCoYielded:
    return "yielded";
  }
  return "unknown";
}

void Coroutine::SetState(State state) const {
  if (state == state_) {
    return;
  }
  if (kCoDebug) {
    std::cerr << Name() << " moving from state " << StateName(state_) << " to "
              << StateName(state) << std::endl;
  }
#if CO_POLL_MODE == CO_POLL_EPOLL
  // In epoll mode we manipulate the epoll fd set based on the state
  // we are leaving and that we are entering.

  // We are leaving this state, remove the epoll fds to prepare for the
  // new state.
  switch (state_) {
  case State::kCoWaiting:
    // Leaving waiting state, remove the wait fds from the poll set
    for (auto &fd : wait_fds_) {
      scheduler_.RemoveEpollFd(&fd);
    }
    break;
  case State::kCoYielded:
    [[fallthrough]];
  case State::kCoReady:
    scheduler_.RemoveEpollFd(&yield_fd_);
    break;
  default:
    break;
  }

  // Add the epoll fds based on the state we are entering.
  switch (state) {
  case State::kCoNew:
    break;
  case State::kCoReady:
    TriggerEvent();
    scheduler_.AddEpollFd(&yield_fd_, EPOLLIN);
    break;
  case State::kCoRunning:
    break;
  case State::kCoWaiting:
    for (auto &fd : wait_fds_) {
      scheduler_.AddEpollFd(&fd, fd.events);
    }
    break;
  case State::kCoYielded:
    scheduler_.AddEpollFd(&yield_fd_, EPOLLIN);
    break;
  case State::kCoDead:
    break;
  }
#endif
  state_ = state;
}

CO_DISABLE_THREAD_SANITIZER
void Coroutine::Exit() const {
  // Tell TSan we are leaving the coroutine fiber and returning to the
  // scheduler before we actually switch stacks.
  CO_TSAN_SWITCH_TO_FIBER(scheduler_.tsan_fiber_);
  SETCONTEXT(exit_);
}

void Coroutine::Start() {
  if (state_ == State::kCoNew) {
    SetState(State::kCoReady);
  }
}


int MakeTimer([[maybe_unused]] const Coroutine *coroutine, uint64_t ns) {
#if CO_TIMER_MODE == CO_TIMER_EVENT
  // macOS uses a kqueue.
  int kq = kqueue();
  struct kevent e;

  EV_SET(&e, 1, EVFILT_TIMER, EV_ADD, NOTE_NSECONDS, ns, 0);
  kevent(kq, &e, 1, NULL, 0, NULL);
  return kq;
#elif CO_TIMER_MODE == CO_TIMER_TIMERFD
  // Relative CLOCK_MONOTONIC timerfd. Compute nsec without `%` — DaveCC's
  // udiv for (delay/1e9) can clobber the dividend before (delay%1e9) runs.
  struct itimerspec new_value;
  constexpr uint64_t kBillion = 1000000000LL;
  uint64_t delay = ns == 0 ? 1 : ns;
  uint64_t sec = delay / kBillion;
  new_value.it_value.tv_sec = static_cast<time_t>(sec);
  new_value.it_value.tv_nsec = static_cast<long>(delay - sec * kBillion);
  new_value.it_interval.tv_sec = 0;
  new_value.it_interval.tv_nsec = 0;
  int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
  timerfd_settime(fd, 0, &new_value, NULL);
  return fd;
#elif CO_TIMER_MODE == CO_TIMER_POSIX
  // POSIX timer_create with pipe
  int pipe_fds[2];
  if (pipe(pipe_fds) == -1) {
    return -1;
  }
  
  int read_fd = pipe_fds[0];
  int write_fd = pipe_fds[1];
  
  // Set pipe to non-blocking
  int flags = fcntl(read_fd, F_GETFL, 0);
  fcntl(read_fd, F_SETFL, flags | O_NONBLOCK);
  flags = fcntl(write_fd, F_GETFL, 0);
  fcntl(write_fd, F_SETFL, flags | O_NONBLOCK);
  
  // Set pipe buffer size to minimum possible
  // On systems that support F_SETPIPE_SZ (Linux, QNX), try to set to smallest size
  // The minimum is typically one page (4096 bytes) or PIPE_BUF, whichever is smaller
#ifdef F_SETPIPE_SZ
  // Try to set to the smallest reasonable value (one page = 4096 bytes)
  // This is typically the minimum pipe buffer size on most systems
  long min_buffer_size = 4096;
  if (fcntl(read_fd, F_SETPIPE_SZ, min_buffer_size) != -1) {
    fcntl(write_fd, F_SETPIPE_SZ, min_buffer_size);
  } else {
    // Fallback to PIPE_BUF if 4096 fails
    if (fcntl(read_fd, F_SETPIPE_SZ, PIPE_BUF) != -1) {
      fcntl(write_fd, F_SETPIPE_SZ, PIPE_BUF);
    }
  }
#endif
    
  // Create a POSIX timer with SIGEV_THREAD notification
  // The thread function will write to the pipe when timer expires
  struct sigevent se;
  se.sigev_notify = SIGEV_THREAD;
  se.sigev_notify_function = [](union sigval sv) {
    const Coroutine *coroutine = static_cast<const Coroutine*>(sv.sival_ptr);
    if (coroutine && coroutine->posix_timer_write_fd_ != -1) {
      // Write to pipe to signal timer expiration
      // Ignore errors - pipe may have been closed by cleanup
      // posix_timer_write_fd_ is mutable so we can access it through const pointer
      char c = 1;
      write(coroutine->posix_timer_write_fd_, &c, 1);
    }
  };
  se.sigev_notify_attributes = nullptr;
  se.sigev_value.sival_ptr = const_cast<void*>(static_cast<const void*>(coroutine));  // void* doesn't preserve const, but lambda casts back to const
  
  timer_t timer_id;
  if (timer_create(CLOCK_REALTIME, &se, &timer_id) == -1) {
    close(read_fd);
    close(write_fd);
    return -1;
  }
  
  // Set up the timer to expire after ns nanoseconds
  struct itimerspec its;
  constexpr uint64_t kBillion = 1000000000LL;
  its.it_value.tv_sec = ns / kBillion;
  its.it_value.tv_nsec = ns % kBillion;
  its.it_interval.tv_sec = 0;
  its.it_interval.tv_nsec = 0;
  
  if (timer_settime(timer_id, 0, &its, nullptr) == -1) {
    timer_delete(timer_id);
    close(read_fd);
    close(write_fd);
    return -1;
  }
  
  // Store timer resources directly in the coroutine
  coroutine->posix_timer_id_ = timer_id;
  coroutine->posix_timer_active_ = true;
  coroutine->posix_timer_read_fd_ = read_fd;
  coroutine->posix_timer_write_fd_ = write_fd;
 
  return read_fd;
#else
#error "Unknown timer mode"
#endif
}

int Coroutine::EndOfWait(int timer_fd) const {
  wait_fds_.clear();
  if (timer_fd != -1) {
#if CO_TIMER_MODE == CO_TIMER_POSIX
    if (timer_fd == posix_timer_read_fd_) {
      CleanupPosixTimer();
    } else {
      close(timer_fd);
    }
#else
    close(timer_fd);
#endif
  }
  if (abort_fd_.IsValid() && wait_result_ == abort_fd_.poll_fd) {
    abort_pending_ = true;
    throw AbortException();
  }
  if (wait_result_ == timer_fd) {
    return -1;
  }
  // A garbage value as the Resume() value will be returned as garbage.
  return wait_result_;
}

int Coroutine::AddTimeout(uint64_t timeout_ns) const {
  int timer_fd = -1;
  /* Same floor as Nanosleep: sub-ms timeouts busy-loop under level-triggered
   * epoll. Treat as "no timeout fd" and let the wait complete via the real
   * fds / yield path. */
  if (timeout_ns >= 1000000ull) {
    timer_fd = MakeTimer(this, timeout_ns);
#if CO_POLL_MODE == CO_POLL_EPOLL
    wait_fds_.push_back(YieldedCoroutine(this, timer_fd, EPOLLIN));
#else
    struct pollfd timerfd = {.fd = timer_fd, .events = POLLIN};
    wait_fds_.push_back(timerfd);
#endif
  }
  return timer_fd;
}

void Coroutine::AddAbortFd() const {
  if (!scheduler_.aborts_enabled_) {
    return;
  }
  if (!abort_fd_.IsValid()) {
    abort_fd_ = EventFd::CreateAbort();
  }
#if CO_POLL_MODE == CO_POLL_EPOLL
  wait_fds_.push_back(YieldedCoroutine(this, abort_fd_.poll_fd, EPOLLIN));
#else
  struct pollfd abortfd = {.fd = abort_fd_.poll_fd, .events = POLLIN};
  wait_fds_.push_back(abortfd);
#endif
}

int Coroutine::PollWithMutableFds(std::vector<struct pollfd> &fds) const {
  // We use poll here regardless of the CO_POLL_MODE since it's just
  // a simple check of the fd status.
  if (interrupt_fd_ != -1) {
    struct pollfd ifd = {.fd = interrupt_fd_, .events = POLLIN, .revents = 0};
    fds.push_back(ifd);
  }
  nfds_t nfds = 0;
  if (!PollNfdsFromSize(fds.size(), &nfds)) {
    return -1;
  }
  int ret = ::poll(fds.data(), nfds, 0);
  if (ret <= 0) {
    return -1;
  }
  for (auto &pfd : fds) {
    if (pfd.revents & (pfd.events | POLLOUT)) {
      return pfd.fd;
    }
  }
  return -1;
}


void Coroutine::AddToUserWaitFds(int fd, uint32_t event_mask) const {
#if CO_POLL_MODE == CO_POLL_EPOLL
  wait_fds_.push_back(YieldedCoroutine(this, fd, event_mask));
#else
  wait_fds_.push_back({.fd = fd, .events = PollEventsFromMask(event_mask)});
#endif
}

int Coroutine::WaitOnUserWaitFds(uint64_t timeout_ns) const {
#if CO_POLL_MODE == CO_POLL_EPOLL
  if (interrupt_fd_ != -1) {
    wait_fds_.push_back(YieldedCoroutine(this, interrupt_fd_, EPOLLIN));
  }
#else
  if (interrupt_fd_ != -1) {
    struct pollfd ifd = {.fd = interrupt_fd_, .events = POLLIN};
    wait_fds_.push_back(ifd);
  }
#endif

  AddAbortFd();
  int timer_fd = AddTimeout(timeout_ns);
  yielded_address_ = __builtin_return_address(0);
  last_tick_ = scheduler_.TickCount();
  SetState(State::kCoWaiting);
  SWAPCONTEXT(resume_, scheduler_.YieldCtx());
  // Get here when resumed.
  return EndOfWait(timer_fd);
}

void Coroutine::Nanosleep(uint64_t ns) const {
  /* Sub-ms sleeps are yields. A 1ns timerfd stays level-triggered ready and
   * busy-loops the epoll scheduler (seen after Capcom↔FlightDirector Init
   * when a wait timeout collapses to 0/1ns). */
  if (ns < 1000000ull) {
    Yield();
    return;
  }
  int timer = MakeTimer(this, ns);
  Wait(timer);
#if CO_TIMER_MODE == CO_TIMER_POSIX
  CleanupPosixTimer();
#else
  close(timer);
#endif
  if (abort_pending_) {
    throw AbortException();
  }
}

#if CO_TIMER_MODE == CO_TIMER_POSIX

void Coroutine::CleanupPosixTimer() const {
  // This needs to be idempotent as it is called in the destructor and might have already
  // been called after a Wait has finished.
  if (posix_timer_active_) {
    // Disarm the timer first
    struct itimerspec its;
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = 0;
    its.it_interval.tv_sec = 0;
    its.it_interval.tv_nsec = 0;
    timer_settime(posix_timer_id_, 0, &its, nullptr);
    timer_delete(posix_timer_id_);
    posix_timer_id_ = {};
    posix_timer_active_ = false;
  }
  
  if (posix_timer_write_fd_ != -1) {
    close(posix_timer_write_fd_);
    posix_timer_write_fd_ = -1;
  }
  
  if (posix_timer_read_fd_ != -1) {
    close(posix_timer_read_fd_);
    posix_timer_read_fd_ = -1;
  }
}

#endif

void Coroutine::TriggerEvent() const { event_fd_.Trigger(); }

void Coroutine::ClearEvent() const { event_fd_.Clear(); }

#if CO_POLL_MODE == CO_POLL_POLL
void Coroutine::AddPollFds(std::vector<struct pollfd> &pollfds,
                           std::vector<Coroutine *> &covec) {
  switch (state_) {
  case State::kCoReady:
    [[fallthrough]];
  case State::kCoYielded:
    pollfds.push_back(
        {.fd = event_fd_.poll_fd, .events = POLLIN, .revents = 0});
    covec.push_back(this);
    break;
  case State::kCoWaiting:
    for (auto &fd : wait_fds_) {
      pollfds.push_back(fd);
      covec.push_back(this);
    }
    break;
  case State::kCoNew:
    [[fallthrough]];
  case State::kCoRunning:
    [[fallthrough]];
  case State::kCoDead:
    break;
  }
}
#endif

std::string Coroutine::ToString() const {
  if (IsAlive() && to_string_callback_ != nullptr) {
    return to_string_callback_();
  }
  return MakeDefaultString();
}

std::string Coroutine::MakeDefaultString() const {
  const char *state = StateName(state_);
  char buffer[256];
  snprintf(buffer, sizeof(buffer), "Coroutine %d: %s: state: %s: address: %p",
           id_, name_.c_str(), state, yielded_address_);
  return buffer;
}

void Coroutine::Show() const {
  fprintf(stderr, "%s\n", MakeDefaultString().c_str());
}

bool Coroutine::IsAlive() const { return scheduler_.IdExists(id_); }

void Coroutine::CallNonTemplate(Coroutine &callee) const {
  // Tell the callee that it's being called.
  callee.caller_ = this;

  // Start the callee running if it's not already running.  If it's running
  // we trigger its event to wake it up.
  if (callee.state_ == State::kCoNew) {
    callee.Start();
  } else {
    callee.TriggerEvent();
  }
  SetState(State::kCoYielded);
  last_tick_ = scheduler_.TickCount();
  SWAPCONTEXT(resume_, scheduler_.YieldCtx());

  // When we get here, the callee has done its work.  Remove this coroutine's
  // state from it.
  callee.caller_ = nullptr;
}

void Coroutine::Yield() const {
  yielded_address_ = __builtin_return_address(0);
  last_tick_ = scheduler_.TickCount();
  SetState(State::kCoYielded);
  TriggerEvent();
  SWAPCONTEXT(resume_, scheduler_.YieldCtx());

  // We get here when resumed.  We ignore the result of setjmp as we
  // are not waiting for anything and there is no yield with timeout
  // since the coroutine is automatically rescheduled.  If you want to
  // sleep, use the various Sleep functions.
  if (abort_pending_) {
    throw AbortException();
  }
}

void Coroutine::YieldToScheduler() const {
  SWAPCONTEXT(resume_, scheduler_.YieldCtx());
}

void Coroutine::YieldNonTemplate() const {
  if (caller_ != nullptr) {
    // Tell caller that there's a value available.
    caller_->TriggerEvent();
  }

  // Yield control to another coroutine but don't trigger a wakup event.
  // This will be done when another call is made.
  SetState(State::kCoYielded);
  last_tick_ = scheduler_.TickCount();
  SWAPCONTEXT(resume_, scheduler_.YieldCtx());

  // We get here when resumed from another call.
  if (abort_pending_) {
    throw AbortException();
  }
}

CO_DISABLE_THREAD_SANITIZER
void Coroutine::InvokeFunction() {
  try {
    function_(*this);
  } catch (const AbortException &) {
    // Coroutine was aborted, just exit.
  }
#if defined(CO_ADDRESS_SANITIZER)
  __sanitizer_finish_switch_fiber(nullptr, nullptr, nullptr);
#endif
  // The coroutine body has returned; the assembly trampoline (or the
  // ucontext uc_link/getcontext+setcontext path) is about to switch back to
  // the scheduler.  This function and __co_Invoke must not have TSan
  // entry/exit hooks because they return after changing fibers.
  CO_TSAN_SWITCH_TO_FIBER(scheduler_.tsan_fiber_);
}

// We use an intermediate function to do the invocation of
// the coroutine's function because we really want to avoid
// having mangled names coded into the assembly language in
// the Resume function.  A new compiler might change the
// name mangling rules and that would break the build.
extern "C" {
CO_DISABLE_THREAD_SANITIZER
void __co_Invoke(Coroutine *c) { c->InvokeFunction(); }
}

CO_DISABLE_ADDRESS_SANITIZER
CO_DISABLE_THREAD_SANITIZER
void Coroutine::Resume(int value) const {
  if (aborted_) {
    // Cannot resume an aborted coroutine.
    SetState(State::kCoDead);
    scheduler_.RemoveCoroutine(this);
    SETCONTEXT(scheduler_.YieldCtx());
    return;
  }
  if (abort_pending_) {
    aborted_ = true;
  }
  switch (state_) {
  case State::kCoReady:
// Initial invocation of the coroutine.  We need to do a bit
// of magic to switch to the coroutine's stack and invoke
// the function using the stack.  When the function returns
// we longjmp to the exit environment with the stack restored
// to the current one, which is the stack used by the
// CoroutineScheduler.
#if defined(CO_ADDRESS_SANITIZER)
    __sanitizer_start_switch_fiber(&scheduler_.fake_stack_, stack_.data(),
                                   stack_.size());
#endif
    // Tell TSan we are about to switch from the scheduler to this
    // coroutine's fiber before doing the actual stack switch below.
    CO_TSAN_SWITCH_TO_FIBER(tsan_fiber_);
    SetState(State::kCoRunning);
    yielded_address_ = nullptr;
#if CO_CTX_MODE == CO_CTX_SETJMP
    if (setjmp(exit_) == 0) {
      const void *sp =
          reinterpret_cast<const char *>(stack_.data()) + stack_.size();
      jmp_buf &exit_state = exit_;

// clang-format off
#if defined(__aarch64__)
      asm("mov x12, sp\n"     // Save current stack pointer.
          "mov x13, x29\n"    // Save current frame pointer
          "sub sp, %0, #32\n" // Set new stack pointer.
          "stp x12, x13, [sp, #16]\n"
          "str %1, [sp, #0]\n" // Save exit state to stack.
          "mov x0, %2\n"
          "bl " SYM(__co_Invoke) "\n"
          "ldr x0, [sp, #0]\n" // Restore exit state.
          "ldp x12, x29, [sp, #16]\n"
          "mov sp, x12\n" // Restore stack pointer
          "mov w1, #1\n"
          "bl " SYM(longjmp) "\n"
          :
          : "r"(sp), "r"(exit_state), "r"(this)
          : "x12", "x13");

#elif defined(__x86_64__)
      asm("movq %%rsp, %%r14\n" // Save current stack pointer.
          "movq %%rbp, %%r15\n" // Save current frame pointer
          "movq %0, %%rsp\n"
          "pushq %%r14\n"    // Push rsp
          "pushq %%r15\n"    // Push rbp
          "pushq %1\n"       // Push env
          "subq $8, %%rsp\n" // Align to 16
          "movq %2, %%rdi\n" // this
          "call " SYM(__co_Invoke) "\n"
          "addq $8, %%rsp\n" // Remove alignment.
          "popq %%rdi\n"     // Pop env
          "popq %%rbp\n"
          "popq %%rsp\n"
          "movl $1, %%esi\n"
          "call " SYM(longjmp) "\n"
          :
          : "r"(sp), "r"(exit_state), "r"(this)
          : "%r14", "%r15");
#else
#error "Unknown architecture"
#endif
      // clang-format on
    }
#else
    GETCONTEXT(exit_);
    // We will get here when the coroutines's function returns.
    if (first_resume_) {
      first_resume_ = false;
      // This is the first time we have been resumed so set the context
      // to that set up by makecontext.  This will set the stack and invoke
      // the function.
      SETCONTEXT(resume_);
    }
#endif

    // Trigger the caller when we exit.
    if (caller_ != nullptr) {
      caller_->TriggerEvent();
    }
    // Functor returned, we are dead.
    SetState(State::kCoDead);
    scheduler_.RemoveCoroutine(this);
    SETCONTEXT(scheduler_.YieldCtx());
    break;
  case State::kCoYielded:
    [[fallthrough]];
  case State::kCoWaiting:
    SetState(State::kCoRunning);
    wait_result_ = value;
    // Switch TSan over to the coroutine's fiber before we resume it.
    CO_TSAN_SWITCH_TO_FIBER(tsan_fiber_);
    SETCONTEXT(resume_);
    break;
  case State::kCoRunning:
    [[fallthrough]];
  case State::kCoNew:
    // Should never get here.
    break;
  case State::kCoDead:
#if defined(CO_ADDRESS_SANITIZER)
    __sanitizer_start_switch_fiber(&scheduler_.fake_stack_, stack_.data(),
                                   stack_.size());
#endif
    SETCONTEXT(exit_);
    break;
  }
}

void Coroutine::Abort() const {
  abort_pending_ = true;
  abort_fd_.Trigger();
}

void Coroutine::GetAllFds(std::vector<int> &fds) const {
  if (event_fd_.poll_fd != -1) {
    fds.push_back(event_fd_.poll_fd);
  }
  if (state_ == State::kCoWaiting) {
    for (auto &fd : wait_fds_) {
      fds.push_back(fd.fd);
    }
  }
}

CoroutineScheduler::CoroutineScheduler() {
  interrupt_fd_ = EventFd::Create();
  co_interrupt_fd_ = EventFd::Create();
#if CO_POLL_MODE == CO_POLL_EPOLL
  epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
  if (epoll_fd_ == -1) {
    std::cerr << "Failed to create epoll fd: " << strerror(errno) << std::endl;
    abort();
  }
  AddEpollFd(interrupt_fd_.poll_fd, EPOLLIN);
  AddEpollFd(co_interrupt_fd_.poll_fd, EPOLLIN);
#endif
}

CoroutineScheduler::~CoroutineScheduler() {
#if CO_POLL_MODE == CO_POLL_EPOLL
  if (epoll_fd_ != -1) {
    close(epoll_fd_);
  }
#endif
  interrupt_fd_.Close();
  co_interrupt_fd_.Close();
}


#if CO_POLL_MODE == CO_POLL_EPOLL

void CoroutineScheduler::AddEpollFd(int fd, uint32_t events) {
  if (fd == -1) {
    return;
  }
  if (kCoDebug) {
    std::cerr << epoll_fd_ << " adding raw epoll fd " << fd << std::endl;
  }
  struct epoll_event event;
  memset(&event, 0, sizeof(event));
  event.events = events;
  event.data.fd = fd;
  int e = epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event);
  if (e == -1) {
    std::cerr << epoll_fd_ << " epoll_ctl add failed: " << errno << ": "
              << strerror(errno) << std::endl;
    abort();
  }
  num_epoll_events_++;
}

void CoroutineScheduler::AddEpollFd(YieldedCoroutine *c, uint32_t events) {
  if (c->fd == -1) {
    return;
  }
  if (kCoDebug) {
    std::cerr << epoll_fd_ << " adding coroutine epoll fd " << c->fd
              << std::endl;
  }
  auto it = waiting_coroutines_.find(c->fd);
  struct epoll_event event;
  memset(&event, 0, sizeof(event));
  event.events = events;
  event.data.fd = c->fd;
  if (it == waiting_coroutines_.end()) {
    absl::flat_hash_set<YieldedCoroutine *> s;
    s.insert(c);
    int e = epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, c->fd, &event);
    if (e == -1 && errno == EEXIST) {
      /* Kernel still has this fd (close/reuse desync with our fd-number
       * map, or a prior RemoveEpollFd that skipped DEL). Refresh interest. */
      e = epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, c->fd, &event);
    }
    if (e == -1) {
      std::cerr << epoll_fd_ << " epoll_ctl add 2 failed: " << c->fd << " "
                << errno << ": " << strerror(errno) << std::endl;
      abort();
    }
    num_epoll_events_++;
    waiting_coroutines_.insert(std::make_pair(c->fd, std::move(s)));
  } else {
    it->second.insert(c);
    /* Map already tracked the fd number, but DaveOS keys epoll by File*.
     * After close()+accept() reuse the new File* may not be in the kernel
     * set — force ADD/MOD so the new description is watched. */
    int e = epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, c->fd, &event);
    if (e == -1 && (errno == EEXIST || errno == EIO || errno == 0)) {
      e = epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, c->fd, &event);
    }
    if (e == -1) {
      std::cerr << epoll_fd_ << " epoll_ctl add 2 failed: " << c->fd << " "
                << errno << ": " << strerror(errno) << std::endl;
      abort();
    }
  }
}

void CoroutineScheduler::RemoveEpollFd(YieldedCoroutine *c) {
  if (c->fd == -1) {
    return;
  }
  if (kCoDebug) {
    std::cerr << epoll_fd_ << " removing coroutine epoll fd " << c->fd
              << std::endl;
  }
  auto it = waiting_coroutines_.find(c->fd);
  if (it == waiting_coroutines_.end()) {
    // Not found, nothing to do.
    return;
  }
  auto &list = it->second;
  list.erase(c);
  if (!list.empty()) {
    return;
  }
  struct epoll_event event = {.events = EPOLLIN, .data = {.ptr = nullptr}};
  int e = epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, c->fd, &event);
  if (e == -1) {
    /* EBADF/ENOENT: fd already gone. DaveOS close() also strips epoll
     * interest, and its libc maps every error to -1 with EIO (or leaves
     * errno 0), so tolerate those too. */
    if (errno != EBADF && errno != ENOENT && errno != EIO && errno != 0) {
      std::cerr << epoll_fd_ << " epoll_ctl remove failed: " << c->fd << " "
                << errno << ": " << strerror(errno) << std::endl;
      abort();
    }
  }
  num_epoll_events_--;
  waiting_coroutines_.erase(c->fd);
}

#else
void CoroutineScheduler::BuildPollFds(PollState *poll_state) {
  poll_state->pollfds.clear();
  poll_state->coroutines.clear();

  poll_state->pollfds.push_back(
      {.fd = interrupt_fd_.poll_fd, .events = POLLIN, .revents = 0});
  poll_state->pollfds.push_back(
      {.fd = co_interrupt_fd_.poll_fd, .events = POLLIN, .revents = 0});
  for (auto *c : coroutines_) {
    auto state = c->GetState();
    if (state == Coroutine::State::kCoNew ||
        state == Coroutine::State::kCoRunning ||
        state == Coroutine::State::kCoDead) {
      continue;
    }
    c->AddPollFds(poll_state->pollfds, poll_state->coroutines);
    if (state == Coroutine::State::kCoReady) {
      // Coroutine is ready to go, trigger its event so that we can start
      // it.
      c->TriggerEvent();
    }
  }
}
#endif

void CoroutineScheduler::Run() {
  running_ = true;
  // The running flag is set on entry, which would discard a Stop() that
  // already arrived. Keep that stop pending until this run observes it.
  if (stop_requested_.exchange(false)) {
    running_ = false;
    return;
  }
  // A stop during this run must not suppress the next one. This also covers
  // the early return below.
  struct ClearStopRequest {
    std::atomic<bool> &flag;
    ~ClearStopRequest() { flag.store(false); }
  } clear_stop_request{stop_requested_};

  co::scheduler = this; // Thread local.
#if defined(CO_THREAD_SANITIZER)
  // Capture the TSan fiber for the thread that runs the scheduler loop.  It
  // has to be captured here (rather than in the constructor) because the
  // scheduler may have been constructed on a different thread from the one
  // that calls Run().  __tsan_get_current_fiber returns the implicit fiber
  // associated with the calling thread.
  if (tsan_fiber_ == nullptr) {
    tsan_fiber_ = __tsan_get_current_fiber();
  }
#endif
#if CO_POLL_MODE == CO_POLL_EPOLL
  std::vector<struct epoll_event> epoll_events;
#endif

  // To support both epoll and poll modes we copy the results
  // into a vector of YieldedCoroutine objects.  There are likely to
  // be a small number of events triggering at once, so this is
  // not a big overhead.
  std::vector<YieldedCoroutine> events;

  while (running_) {
    if (coroutines_.empty()) {
      // No coroutines, nothing to do.
      break;
    }

    if (!running_) {
      break;
    }

    int max_fd = -1;

#if CO_POLL_MODE == CO_POLL_EPOLL
    epoll_events.resize(num_epoll_events_);
    int num_ready =
        epoll_wait(epoll_fd_, epoll_events.data(), epoll_events.size(), -1);
    if (num_ready <= 0) {
      continue;
    }
    if (!running_) {
      break;
    }
    // Copy the epoll_events into the events vector,
    // converting the epoll_event to a YieldedCoroutine.

    events.clear();
    if (num_ready > 0) {
      events.reserve(static_cast<size_t>(num_ready));
    }
    for (int i = 0; i < num_ready; i++) {
      struct epoll_event &event = epoll_events[i];
      if (event.data.fd > max_fd) {
        max_fd = event.data.fd;
      }
      auto it = waiting_coroutines_.find(event.data.fd);
      if (it == waiting_coroutines_.end()) {
        if (event.data.fd == interrupt_fd_.poll_fd) {
          events.push_back(YieldedCoroutine(nullptr, interrupt_fd_.poll_fd));
        } else if (event.data.fd == co_interrupt_fd_.poll_fd) {
          events.push_back(YieldedCoroutine(nullptr, co_interrupt_fd_.poll_fd));
        }
        continue;
      }
      for (auto &list : it->second) {
        events.push_back(*list);
      }
    }
    // Sort the events by the time they have been waiting.
    std::sort(events.begin(), events.end(),
              [this](const YieldedCoroutine &a, const YieldedCoroutine &b) {
                if (a.fd == interrupt_fd_.poll_fd ||
                    b.fd == interrupt_fd_.poll_fd) {
                  // Interrupt fd always goes first.
                  return true;
                }
                if (a.fd == co_interrupt_fd_.poll_fd ||
                    b.fd == co_interrupt_fd_.poll_fd) {
                  // Co interrupt fd always goes last.
                  return false;
                }
                return a.co->LastTick() < b.co->LastTick();
              });

#else
    // Poll mode.
    BuildPollFds(&poll_state_);
    nfds_t nfds = 0;
    if (!PollNfdsFromSize(poll_state_.pollfds.size(), &nfds)) {
      return;
    }
    int num_ready = ::poll(poll_state_.pollfds.data(), nfds, -1);
    if (num_ready <= 0) {
      continue;
    }
    if (!running_) {
      break;
    }
    // Copy all triggered pollfds into the events vector.
    events.clear();
    if (num_ready > 0) {
      events.reserve(static_cast<size_t>(num_ready));
    }
    constexpr size_t kNumReservedFds = 2;
    for (size_t i = 0; i < poll_state_.pollfds.size(); i++) {
      if (poll_state_.pollfds[i].fd > max_fd) {
        max_fd = poll_state_.pollfds[i].fd;
      }
      if (poll_state_.pollfds[i].revents != 0) {
        if (i < kNumReservedFds) {
          // Interrupt fds.
          YieldedCoroutine c = {nullptr, poll_state_.pollfds[i].fd, 0};
          events.push_back(c);
          continue;
        }
        YieldedCoroutine c = {poll_state_.coroutines[i - kNumReservedFds],
                              poll_state_.pollfds[i].fd, 0};
        events.push_back(c);
      }
    }

    // Sort the events by the time they have been waiting.
    std::sort(events.begin(), events.end(),
              [this](const YieldedCoroutine &a, const YieldedCoroutine &b) {
                if (a.fd == interrupt_fd_.poll_fd ||
                    b.fd == interrupt_fd_.poll_fd) {
                  // Interrupt fd always goes first.
                  return true;
                }
                if (a.fd == co_interrupt_fd_.poll_fd ||
                    b.fd == co_interrupt_fd_.poll_fd) {
                  // Co interrupt fd always goes last.
                  return false;
                }
                return a.co->LastTick() < b.co->LastTick();
              });
#endif

    // Keep this out of a register.
    volatile int index = 0;

    // We need to keep track of which coroutines have been triggered.
    BitSet triggered(coroutine_ids_.SizeInBits());

    // To keep track of the file descriptors we have already processed.  This is
    // so that we can check that a coroutine that is waiting for the same fd
    // isn't resumed when the fd is no longer ready.
    BitSet processed_fds(max_fd + 1);

    // Build the context/jmp_buf for the yield.  This is where coroutines
    // will yield to.
    GETCONTEXT(yield_);
    // We are back on the scheduler stack (not inside any coroutine).
    co::self = nullptr;

    // This loop resumes all ready coroutines once each.  It allows
    // the scheduler to scale linearly with the number of ready
    // coroutines.
    for (;;) {
      // We get here on a coroutine yield.  The "index" variable is
      // our current position in the events vector.
      if (!running_) {
        break;
      }
      if (index >= num_ready) {
        break;
      }
      const int old_index = index;
      YieldedCoroutine *c = &events[static_cast<size_t>(old_index)];
      index = old_index + 1;
      if (c->fd == interrupt_fd_.poll_fd) {
        interrupt_fd_.Clear();
        continue;
      }
      if (c->fd == co_interrupt_fd_.poll_fd) {
        // Coroutine interrupt triggered, don't clear it.
        continue;
      }

      if (c->co == nullptr) {
        // Shouldn't happen.
        continue;
      }
      tick_count_++;

      std::uint32_t fd_bit = 0;
      if (FdToBitIndex(c->fd, &fd_bit) && processed_fds.Contains(fd_bit)) {
        // Since we can have more than one coroutine waiting for an fd we need
        // to check that the fd is still ready to prevent blocking.  We only do
        // this if the fd is in blocking mode.
        int e = fcntl(c->fd, F_GETFL, 0);
        if (e != -1 && (e & O_NONBLOCK) == 0) {
          struct pollfd pfd = {c->fd, int16_t(c->events), 0};
          poll(&pfd, 1, 0);
          if ((pfd.revents & (int16_t(c->events) | POLLHUP)) == 0) {
            // Fd is not ready so we would block.  Don't resume the
            // coroutine.
            if (kCoDebug) {
              std::cerr << "Coroutine " << c->co->Name() << " is blocked on fd "
                        << c->fd << std::endl;
            }
            continue;
          }
        }
      }
      if (FdToBitIndex(c->fd, &fd_bit)) {
        processed_fds.Set(fd_bit);
      }

      // Clear the event for the corouutine since we will be resuming
      // it.
      c->co->ClearEvent();

      // Only trigger a coroutine once in this loop.
      if (triggered.Contains(c->co->Id())) {
        continue;
      }
      triggered.Set(c->co->Id());

      // Set the thread local 'self' to point to the the currently running
      // coroutine.
      co::self = c->co;
      OnResume(c->co);
      c->co->Resume(c->fd);
      // Never get here.
    }
    CommitDeletions();
  }
}

co::Coroutine *CoroutineScheduler::Spawn(std::function<void(co::Coroutine *)> f,
                                         CoroutineOptions opts) {
  auto co = std::make_unique<co::Coroutine>(*this, f, opts);
  auto cp = co.get();
  owned_coroutines_.insert(std::move(co));
  return cp;
}

co::Coroutine *CoroutineScheduler::Spawn(std::function<void()> f,
                                         CoroutineOptions opts) {
  auto co = std::make_unique<co::Coroutine>(*this, f, opts);
  auto cp = co.get();
  owned_coroutines_.insert(std::move(co));
  return cp;
}

#if CO_POLL_MODE == CO_POLL_POLL
void CoroutineScheduler::GetPollState(PollState *poll_state) {
  BuildPollFds(poll_state);
}
#endif

void CoroutineScheduler::AddCoroutine(Coroutine *c) {
  coroutines_.push_back(c);
}

// Removes a coroutine but doesn't destruct it.  The coroutines's id will
// be removed and can be reused immediately after the completion callback
// is called.
void CoroutineScheduler::RemoveCoroutine(const Coroutine *c) {
  deletions_.insert(c);
}

void CoroutineScheduler::CommitDeletions() {
  for (auto *c : deletions_) {
    coroutine_ids_.Free(c->Id());
    last_freed_coroutine_id_ = c->Id();

    for (auto it = coroutines_.begin(); it != coroutines_.end(); it++) {
      if (*it == c) {
        coroutines_.erase(it);
        // Call completion callback to allow for external memory management.
        if (completion_callback_ != nullptr) {
          completion_callback_(const_cast<Coroutine *>(c));
        }
        if (owned_coroutines_.contains(c)) {
          owned_coroutines_.erase(c);
        }
        break;
      }
    }
  }
  deletions_.clear();
}

uint32_t CoroutineScheduler::AllocateId() {
  uint32_t id;
  if (last_freed_coroutine_id_ != -1U) {
    id = last_freed_coroutine_id_;
    last_freed_coroutine_id_ = -1U;
    coroutine_ids_.Set(id);
  } else {
    id = coroutine_ids_.Allocate();
  }
  return id;
}

void CoroutineScheduler::TriggerInterrupt() const {
  co_interrupt_fd_.Trigger();
}

void CoroutineScheduler::Stop() {
  stop_requested_.store(true);
  if (abort_on_stop_) {
    // Abort all coroutines.
    for (auto *c : coroutines_) {
      c->Abort();
    }
  } else {
    running_ = false;
  }
  interrupt_fd_.Trigger();
}

void CoroutineScheduler::Show() {
  for (auto *co : coroutines_) {
    co->Show();
  }
}

std::vector<std::string> CoroutineScheduler::AllCoroutineStrings() const {
  std::vector<std::string> r;
  for (auto *co : coroutines_) {
    r.emplace_back(co->ToString());
  }
  return r;
}

std::vector<int> CoroutineScheduler::GetAllFds() const {
  std::vector<int> fds;
#if CO_POLL_MODE == CO_POLL_EPOLL
  fds.push_back(epoll_fd_);
#endif
  fds.push_back(interrupt_fd_.poll_fd);
  fds.push_back(co_interrupt_fd_.poll_fd);
  for (auto *co : coroutines_) {
    co->GetAllFds(fds);
  }
  return fds;
}

// Non-invasive coroutine functions.
thread_local const co::Coroutine *self;
thread_local co::CoroutineScheduler *scheduler;

namespace {

class SignalMessageBuffer {
public:
  CO_DISABLE_ADDRESS_SANITIZER
  CO_DISABLE_THREAD_SANITIZER
  void Append(const char *s) {
    if (s == nullptr) {
      return;
    }
    while (*s != '\0' && len_ < sizeof(buf_)) {
      buf_[len_++] = *s++;
    }
  }

  CO_DISABLE_ADDRESS_SANITIZER
  CO_DISABLE_THREAD_SANITIZER
  void AppendBounded(const char *s, size_t max_len) {
    if (s == nullptr) {
      return;
    }
    for (size_t i = 0; i < max_len && s[i] != '\0' && len_ < sizeof(buf_);
         ++i) {
      buf_[len_++] = s[i];
    }
  }

  CO_DISABLE_ADDRESS_SANITIZER
  CO_DISABLE_THREAD_SANITIZER
  void AppendUint(uint64_t val) {
    char tmp[32];
    size_t n = 0;
    do {
      tmp[n++] = static_cast<char>('0' + (val % 10));
      val /= 10;
    } while (val != 0 && n < sizeof(tmp));
    while (n > 0 && len_ < sizeof(buf_)) {
      buf_[len_++] = tmp[--n];
    }
  }

  CO_DISABLE_ADDRESS_SANITIZER
  CO_DISABLE_THREAD_SANITIZER
  void AppendHex(uintptr_t val) {
    Append("0x");
    char tmp[2 * sizeof(uintptr_t)];
    size_t n = 0;
    static constexpr char kHex[] = "0123456789abcdef";
    do {
      tmp[n++] = kHex[val & 0xfU];
      val >>= 4;
    } while (val != 0 && n < sizeof(tmp));
    while (n > 0 && len_ < sizeof(buf_)) {
      buf_[len_++] = tmp[--n];
    }
  }

  CO_DISABLE_ADDRESS_SANITIZER
  CO_DISABLE_THREAD_SANITIZER
  void FlushToStderr() const {
    size_t written = 0;
    while (written < len_) {
      const ssize_t n = ::write(STDERR_FILENO, buf_ + written, len_ - written);
      if (n <= 0) {
        if (n == -1 && errno == EINTR) {
          continue;
        }
        break;
      }
      written += static_cast<size_t>(n);
    }
  }

private:
  char buf_[512];
  size_t len_ = 0;
};

struct ThreadAltStack {
  void *buf = nullptr;
  size_t size = 0;
  stack_t prev_ss = {};
  bool installed = false;
  pid_t installed_pid = -1;

  bool Install() {
    const pid_t cur_pid = ::getpid();
    if (installed && installed_pid == cur_pid) {
      return true;
    }
    if (buf == nullptr) {
      const size_t min_size = 64 * 1024;
      const long raw_sigstksz = static_cast<long>(SIGSTKSZ);
      const size_t sigstksz =
          raw_sigstksz > 0 ? static_cast<size_t>(raw_sigstksz) : 0;
      const size_t alloc_size = std::max(min_size, sigstksz);

      void *mem = ::mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | CO_MAP_ANON, -1, 0);
      if (mem == MAP_FAILED) {
        return false;
      }
      buf = mem;
      size = alloc_size;
    }
    stack_t ss = {};
    ss.ss_sp = buf;
    ss.ss_size = size;
    ss.ss_flags = 0;
    if (::sigaltstack(&ss, &prev_ss) != 0) {
      ::munmap(buf, size);
      buf = nullptr;
      size = 0;
      prev_ss = {};
      installed = false;
      installed_pid = -1;
      return false;
    }
    installed = true;
    installed_pid = cur_pid;
    return true;
  }

  bool Uninstall() {
    if (!installed && buf == nullptr) {
      return true;
    }
    if (installed && installed_pid == ::getpid()) {
      stack_t restore = prev_ss;
      if ((restore.ss_flags & SS_DISABLE) != 0) {
        restore = {};
        restore.ss_flags = SS_DISABLE;
        // macOS checks ss_size >= MINSIGSTKSZ even when SS_DISABLE is set.
        const long raw_min = static_cast<long>(MINSIGSTKSZ);
        restore.ss_size = raw_min > 0 ? static_cast<size_t>(raw_min) : 0;
      }
      if (::sigaltstack(&restore, nullptr) != 0) {
        // Do not unmap if the alternate stack is currently active.
        return false;
      }
    }
    if (buf != nullptr) {
      ::munmap(buf, size);
      buf = nullptr;
      size = 0;
    }
    prev_ss = {};
    installed = false;
    installed_pid = -1;
    return true;
  }

  ~ThreadAltStack() { (void)Uninstall(); }
};

std::mutex g_sig_mutex;
bool g_sig_handler_installed = false;
struct sigaction g_prev_sigsegv = {};
struct sigaction g_prev_sigbus = {};
std::atomic<StackOverflowCallback> g_overflow_callback{nullptr};
thread_local ThreadAltStack g_thread_alt_stack;

CO_DISABLE_ADDRESS_SANITIZER
CO_DISABLE_THREAD_SANITIZER
void ReraiseWithDefault(int sig) {
  struct sigaction dfl = {};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  dfl.sa_flags = 0;
  ::sigaction(sig, &dfl, nullptr);

  sigset_t unblock;
  sigemptyset(&unblock);
  sigaddset(&unblock, sig);
  ::sigprocmask(SIG_UNBLOCK, &unblock, nullptr);

  ::raise(sig);
  ::_exit(128 + sig);
}

CO_DISABLE_ADDRESS_SANITIZER
CO_DISABLE_THREAD_SANITIZER
void WriteDefaultOverflowReport(int sig, const Coroutine *co,
                                void *fault_addr) {
  SignalMessageBuffer msg;
  msg.Append("Coroutine stack overflow detected (signal ");
  msg.AppendUint(static_cast<uint64_t>(sig));
  if (sig == SIGSEGV) {
    msg.Append(" / SIGSEGV");
  } else if (sig == SIGBUS) {
    msg.Append(" / SIGBUS");
  }
  msg.Append("):\n  coroutine: \"");
  msg.AppendBounded(co->Name().c_str(), 128);
  msg.Append("\" (id=");
  msg.AppendUint(co->Id());
  msg.Append(")\n  stack size: ");
  msg.AppendUint(co->GetStackSize());
  msg.Append(" bytes\n  guard page: ");
  const uintptr_t guard_start =
      reinterpret_cast<uintptr_t>(co->GetGuardPage());
  const size_t guard_size = co->GetGuardPageSize();
  msg.AppendHex(guard_start);
  msg.Append(" - ");
  msg.AppendHex(guard_start + guard_size);
  msg.Append(" (");
  msg.AppendUint(guard_size);
  msg.Append(" bytes)\n  fault address: ");
  msg.AppendHex(reinterpret_cast<uintptr_t>(fault_addr));
  msg.Append("\n");
  msg.FlushToStderr();
}

CO_DISABLE_ADDRESS_SANITIZER
CO_DISABLE_THREAD_SANITIZER
void CoroutineStackOverflowSignalHandler(int sig, siginfo_t *info,
                                         void *ucontext) {
  if (info != nullptr && co::self != nullptr &&
      co::self->IsInGuardPage(info->si_addr)) {
    const StackOverflowCallback cb =
        g_overflow_callback.load(std::memory_order_acquire);
    if (cb != nullptr) {
      cb(co::self, info->si_addr);
    } else {
      WriteDefaultOverflowReport(sig, co::self, info->si_addr);
    }
    ReraiseWithDefault(sig);
  }

  // Not a coroutine guard-page fault; forward to the previous handler.
  const struct sigaction &prev =
      (sig == SIGSEGV) ? g_prev_sigsegv : g_prev_sigbus;
  if ((prev.sa_flags & SA_SIGINFO) != 0 && prev.sa_sigaction != nullptr &&
      prev.sa_sigaction != CoroutineStackOverflowSignalHandler) {
    if ((prev.sa_flags & SA_RESETHAND) != 0) {
      struct sigaction dfl = {};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      ::sigaction(sig, &dfl, nullptr);
    }
    prev.sa_sigaction(sig, info, ucontext);
    return;
  }
  if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN &&
      prev.sa_handler != nullptr) {
    if ((prev.sa_flags & SA_RESETHAND) != 0) {
      struct sigaction dfl = {};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      ::sigaction(sig, &dfl, nullptr);
    }
    prev.sa_handler(sig);
    return;
  }
  ReraiseWithDefault(sig);
}

} // namespace

bool InstallStackOverflowHandler(StackOverflowCallback callback) {
  std::lock_guard<std::mutex> lock(g_sig_mutex);

  const bool alt_was_installed =
      g_thread_alt_stack.installed &&
      g_thread_alt_stack.installed_pid == ::getpid();
  if (!g_thread_alt_stack.Install()) {
    return false;
  }

  g_overflow_callback.store(callback, std::memory_order_release);

  if (g_sig_handler_installed) {
    return true;
  }

  // Capture existing handlers before installing ours so the signal handler
  // never observes uninitialized g_prev_* state.
  if (::sigaction(SIGSEGV, nullptr, &g_prev_sigsegv) != 0 ||
      ::sigaction(SIGBUS, nullptr, &g_prev_sigbus) != 0) {
    if (!alt_was_installed) {
      (void)g_thread_alt_stack.Uninstall();
    }
    g_overflow_callback.store(nullptr, std::memory_order_release);
    return false;
  }
  std::atomic_thread_fence(std::memory_order_release);

  struct sigaction sa = {};
  sa.sa_sigaction = CoroutineStackOverflowSignalHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;

  if (::sigaction(SIGSEGV, &sa, nullptr) != 0) {
    if (!alt_was_installed) {
      (void)g_thread_alt_stack.Uninstall();
    }
    g_overflow_callback.store(nullptr, std::memory_order_release);
    return false;
  }

  if (::sigaction(SIGBUS, &sa, nullptr) != 0) {
    ::sigaction(SIGSEGV, &g_prev_sigsegv, nullptr);
    if (!alt_was_installed) {
      (void)g_thread_alt_stack.Uninstall();
    }
    g_overflow_callback.store(nullptr, std::memory_order_release);
    return false;
  }

  g_sig_handler_installed = true;
  return true;
}

bool UninstallStackOverflowHandler() {
  std::lock_guard<std::mutex> lock(g_sig_mutex);

  bool ok = true;
  if (g_sig_handler_installed) {
    if (::sigaction(SIGSEGV, &g_prev_sigsegv, nullptr) != 0) {
      ok = false;
    }
    if (::sigaction(SIGBUS, &g_prev_sigbus, nullptr) != 0) {
      ok = false;
    }
    g_sig_handler_installed = false;
    g_overflow_callback.store(nullptr, std::memory_order_release);
  }

  if (!g_thread_alt_stack.Uninstall()) {
    ok = false;
  }
  return ok;
}

} // namespace co
