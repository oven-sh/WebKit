#include "config.h"
#include "PyCAPI.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

namespace JSC::Py {

static std::atomic<bool> isTripped[NSIG]; // The first says whether any is.
static std::atomic<int> wakeupError;
static int wakeupFile = -1;
static bool warnsOnFullBuffer;
static PyTuple* handlers() { return asTuple(LAZY(newTuple(NSIG))); }
static JSValue timerError() { return STATE(newExceptionType("signal.ItimerError", ty().OSError)); }
static bool canHandleSignals() { return isMainInterpreter() && isMainThread(); }
static bool checkSignalNumber(int signal) { return (signal >= 1 && signal < NSIG) || valueError("signal number out of range"); }

static std::atomic<bool> raisesOnInterrupt;
static void handleSignal(int signal)
{
    SetForScope preserveErrno(errno, 0);
    if (isTripped[signal].exchange(true) && signal == SIGINT && raisesOnInterrupt)
        insistOnInterrupt();
    if (uint8_t byte = signal; wakeupFile != -1 && write(wakeupFile, &byte, 1) < 0 && (warnsOnFullBuffer || errno != EAGAIN))
        wakeupError = errno;
    isTripped[0] = true;
    TRY_VOID(mainRuntime)->requestPendingWork();
    wakeMainThread(*mainRuntime);
}

// The collector suspends threads with one of the signals.
#if OS(DARWIN)
static bool isShared(int) { return false; }
#define SI_TKILL 0
#else
static bool isShared(int signal) { return signal == g_wtfConfig.sigThreadSuspendResume; }
#endif
#if OS(FREEBSD)
#define SI_TKILL SI_LWP
#endif
static void (*handlerOfCollector)(int, siginfo_t*, void*);
static void (*actionOnSharedSignal)(int) = SIG_DFL;
static int deliverShared(int signal) { return actionOnSharedSignal == SIG_DFL ? ::signal(signal, SIG_DFL), kill(getpid(), signal) : actionOnSharedSignal == SIG_IGN ? 0 : (actionOnSharedSignal(signal), 0); }
static std::atomic<int64_t> threadWithErrand; // -1 while it runs.
static const ScopedLambda<void(void*)>* errand;
static void handleShared(int signal, siginfo_t* info, void* context)
{
    if (int64_t thread = threadWithErrand; thread > 0 && thread == nativeThreadID() && threadWithErrand.compare_exchange_strong(thread, -1))
        SetForScope(errno, 0), (*errand)(context), threadWithErrand = 0;
    if (info->si_code != SI_TKILL && (info->si_pid || actionOnSharedSignal != SIG_DFL))
        deliverShared(signal);
    handlerOfCollector(signal, info, context);
}

static int install(int signal, void (*function)(int))
{
    struct sigaction action { };
    if (isShared(signal) && !sigaction(signal, nullptr, &action)) {
        handlerOfCollector = handlerOfCollector ?: action.sa_sigaction, actionOnSharedSignal = function;
        action.sa_sigaction = handleShared, action.sa_flags = SA_SIGINFO | (function == handleSignal ? 0 : SA_RESTART);
        return sigaction(signal, &action, nullptr);
    }
    action.sa_handler = function;
    action.sa_flags = SA_ONSTACK;
    return sigaction(signal, &action, nullptr);
}

void prepareForErrands() { handlerOfCollector || !isShared(g_wtfConfig.sigThreadSuspendResume) || install(g_wtfConfig.sigThreadSuspendResume, SIG_IGN); }
void interruptForErrand([[maybe_unused]] int64_t thread, [[maybe_unused]] const ScopedLambda<void(void*)>& function)
{
#if OS(LINUX)
    errand = &function, threadWithErrand = thread;
    int patience = syscall(SYS_tgkill, getpid(), thread, g_wtfConfig.sigThreadSuspendResume) ? 0 : 1000; // It may block the signal.
    for (int64_t expected; threadWithErrand && (patience-- > 0 || !threadWithErrand.compare_exchange_strong(expected = thread, 0));)
        usleep(50);
#endif
}

bool tripSignal(int signal)
{
    TRY(signal >= 1 && signal < NSIG);
    if (struct sigaction action; isMainInterpreter() ? handlers()->at(signal) && !handlers()->at(signal).isInt32() : !sigaction(signal, nullptr, &action) && action.sa_handler == handleSignal)
        handleSignal(signal);
    return true;
}

PY_STATIC(defaultHandler, &thisFile)
bool takeInterrupt() { return canHandleSignals() && isTripped[SIGINT].exchange(false) && (rt().hasHandledInterrupt = true); }

bool runSignalHandlers()
{
    if (!isTripped[0] || !canHandleSignals())
        return true;
    isTripped[0] = false;
    ++rt().handledSignalCount, insistOnInterrupt(false);
    for (int signal = 1, mark = pool.size; signal < NSIG; ++signal, drainPool(mark)) {
        if (!isTripped[signal].exchange(false))
            continue;
        rt().hasHandledInterrupt |= signal == SIGINT;
        if (JSValue handler = handlers()->at(signal); !handler.isCell()) {
            raise(ty().OSError, "Signal %i ignored due to race condition", signal);
            reportUnraisable("Exception ignored while calling signal handler");
        } else if (!call(handler, pyInt(signal), orNone(currentFrame()))) {
            isTripped[0] = currentError()->isAsynchronous = true;
            rt().requestPendingWork();
            return false;
        }
    }
    if ((errno = wakeupError.exchange(0)) && !osError())
        reportUnraisable("Exception ignored while trying to write to the signal wakeup fd");
    return true;
}

void signalsDidFork() { std::ranges::fill(isTripped, false), threadWithErrand = 0; }
void restoreSignalHandlers()
{
    if (isMainInterpreter())
        wakeupFile = -1;
    for (int signal = 1; isMainInterpreter() && signal < NSIG; ++signal) {
        if (isTripped[signal] = false; orNone(handlers()->at(signal)).isCell())
            install(signal, SIG_DFL);
        handlers()->set(signal, None);
    }
}

bool convert(JSValue value, sigset_t& mask, Parameter)
{
    sigemptyset(&mask);
    FOR_EACH(item, value) {
        int overflow;
        int64_t signal = TRY(toInt64(item, overflow));
        if (signal <= 0 || signal >= NSIG)
            return valueError("signal number %ld out of range [1; %i]", signal, NSIG - 1);
        TRY(!sigaddset(&mask, signal) || warn(ty().RuntimeWarning, format("invalid signal number %ld, please use valid_signals()", signal)));
    }
    return true;
}
static JSValue setOf(const sigset_t& mask)
{
    PySet* result = newSet();
    for (int signal = 1; signal < NSIG; ++signal)
        TRY(sigismember(&mask, signal) != 1 || result->add(pyInt(signal)));
    return result;
}

// The handlers of the embedder end the process like the default action.
static bool reportsCrash(int signal) { return !rt().config.faultHandler && !rt().isInitialized && std::ranges::contains(std::array { SIGSEGV, SIGILL, SIGBUS, SIGFPE, SIGABRT, SIGTRAP, SIGSYS }, signal); }

PY_STRUCT(struct_siginfo, "signal.struct_siginfo", si_signo, si_code, si_errno, si_pid, si_uid, si_status, si_band)

PY_MODULE(signal, "_signal")(PyModule* module)
{
    ADD_CONSTANTS(module, NSIG, SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGIOT, SIGABRT, SIGFPE, SIGKILL, SIGBUS, SIGSEGV, SIGSYS, SIGPIPE, SIGALRM, SIGTERM, SIGUSR1, SIGUSR2);
#if OS(LINUX)
    module->add("SIGCLD", SIGCHLD);
#endif
    ADD_CONSTANTS(module, SIGCHLD, SIGIO, SIGURG, SIGWINCH, SIGSTOP, SIGTSTP, SIGCONT, SIGTTIN, SIGTTOU, SIGVTALRM, SIGPROF, SIGXCPU, SIGXFSZ, ITIMER_REAL, ITIMER_VIRTUAL, ITIMER_PROF);
#if OS(LINUX)
    ADD_CONSTANTS(module, SIGPWR, SIGPOLL, SIGSTKFLT);
#else
    ADD_CONSTANTS(module, SIGEMT, SIGINFO);
#endif
#if !OS(DARWIN)
    ADD_CONSTANTS(module, SIGRTMIN, SIGRTMAX);
    module->add(TYPE(struct_siginfo));
#endif
    for (int signal = 1; signal < NSIG; ++signal) {
        struct sigaction action;
        handlers()->set(signal, sigaction(signal, nullptr, &action) ? None : action.sa_handler == SIG_IGN || (isShared(signal) && g_wtfConfig.wasThreadSuspendResumeSignalIgnored) ? pyInt(1) : action.sa_handler == SIG_DFL || reportsCrash(signal) || (isShared(signal) && !rt().isInitialized && !install(signal, SIG_DFL)) ? pyInt(0) : None);
    }
    if (isMainInterpreter() && handlers()->at(SIGINT) == pyInt(0) && !install(SIGINT, handleSignal))
        handlers()->set(SIGINT, defaultHandler() = module->dict->get(ID(default_int_handler))), raisesOnInterrupt = true;
    return module->add("SIG_DFL", 0) && module->add("SIG_IGN", 1) && module->add("ItimerError", timerError());
}
DEF(signal, default_int_handler)(int, JSValue) { return raiseObject(ty().KeyboardInterrupt); }
DEF(signal, alarm)(int seconds) { return pyInt(alarm(seconds)); }
DEF(signal, pause)() { return noneIf(allowingThreads(pause) && checkSignals()); }
DEF(signal, raise_signal)(int signal) { return (isShared(signal) ? deliverShared(signal) : ::raise(signal)) ? osError() : noneIf(checkSignals()); }
DEF(signal, getsignal)(int signal) { return checkSignalNumber(signal) ? handlers()->at(signal) : JSValue(); }
DEF(signal, signal)(int signal, JSValue handler)
{
    TRY(canHandleSignals() ? checkSignalNumber(signal) : valueError("signal only works in main thread of the main interpreter"));
    if (handler = canonical(handler); !isCallable(handler) && handler != pyInt(0) && handler != pyInt(1))
        return typeError("signal handler must be signal.SIG_IGN, signal.SIG_DFL, or a callable object");
    TRY(runSignalHandlers());
    if (install(signal, handler.isCell() ? handleSignal : handler.asInt32() ? SIG_IGN : SIG_DFL))
        return osError();
    JSValue previous = handlers()->at(signal);
    handlers()->set(signal, handler);
    raisesOnInterrupt = handlers()->at(SIGINT) == defaultHandler();
    return previous;
}
DEF(signal, strsignal)(int signal)
{
    TRY(checkSignalNumber(signal));
    const char* text = strsignal(signal);
    return strstr(text, "Unknown signal") ? None : newStr(text);
}
DEF(signal, siginterrupt)(int signal, int interrupts)
{
    TRY(checkSignalNumber(signal));
    struct sigaction action;
    sigaction(signal, nullptr, &action);
    action.sa_flags = (action.sa_flags & ~SA_RESTART) | (interrupts ? 0 : SA_RESTART);
    return sigaction(signal, &action, nullptr) ? osError() : None;
}
DEF(signal, set_wakeup_fd)(int file, bool warns)
{
    if (!canHandleSignals())
        return valueError("set_wakeup_fd only works in main thread of the main interpreter");
    if (int flags = file == -1 ? O_NONBLOCK : fcntl(file, F_GETFL); flags < 0 || !(flags & O_NONBLOCK))
        return flags < 0 ? osError() : valueError("the fd %i must be in non-blocking mode", file);
    warnsOnFullBuffer = warns;
    return pyInt(std::exchange(wakeupFile, file));
}
API(PySignal_SetWakeupFd)(int file) { return warnsOnFullBuffer = true, std::exchange(wakeupFile, std::max(file, -1)); }
static std::optional<timeval> toTimeval(JSValue seconds)
{
    int64_t microseconds = divideTime(TRY(timeFromSeconds(seconds, Round::Ceiling)), 1000, Round::Ceiling);
    return timeval { divideTime(microseconds, 1'000'000, Round::Floor), static_cast<int>((microseconds % 1'000'000 + 1'000'000) % 1'000'000) };
}
static JSValue describeTimer(int result, const itimerval& timer)
{
    return result ? raiseFromErrno(timerError()) : tupleOf(pyFloat(timer.it_value.tv_sec + timer.it_value.tv_usec / 1e6), pyFloat(timer.it_interval.tv_sec + timer.it_interval.tv_usec / 1e6));
}
DEF(signal, setitimer)(int which, JSValue seconds, JSValue interval)
{
    itimerval timer { TRY(toTimeval(interval)), TRY(toTimeval(seconds)) }, previous;
    return describeTimer(setitimer(which, &timer, &previous), previous);
}
DEF(signal, getitimer)(int which)
{
    itimerval timer;
    return describeTimer(getitimer(which, &timer), timer);
}
DEF(signal, pthread_sigmask)(int how, sigset_t mask)
{
    sigset_t previous;
    isShared(g_wtfConfig.sigThreadSuspendResume) && sigdelset(&mask, g_wtfConfig.sigThreadSuspendResume);
    return (errno = pthread_sigmask(how, &mask, &previous)) ? osError() : checkSignals() ? setOf(previous) : JSValue();
}
DEF(signal, pthread_kill)(Masked<unsigned long> thread, int signal)
{
    TRY(AUDIT("signal.pthread_kill", pyInt(thread.value), pyInt(signal)));
    isShared(signal) && deliverShared(signal);
    return (errno = pthread_kill(std::bit_cast<pthread_t>(thread.value), signal)) ? osError() : noneIf(checkSignals());
}
DEF(signal, sigpending)()
{
    sigset_t mask;
    return sigpending(&mask) ? osError() : setOf(mask);
}
DEF(signal, valid_signals)()
{
    sigset_t mask;
    sigfillset(&mask);
    return setOf(mask);
}
DEF(signal, sigwait)(sigset_t mask)
{
    int signal;
    return (errno = allowingThreads([&] { return sigwait(&mask, &signal); })) ? osError() : pyInt(signal);
}
#if !OS(DARWIN)
static JSValue waitForSignal(const sigset_t& mask, Deadline deadline)
{
    siginfo_t info;
    if (TRY(retryingCall([&] {
        Nanoseconds remaining = deadline.remaining();
        timespec time { remaining / 1'000'000'000, remaining % 1'000'000'000 };
        return sigtimedwait(&mask, &info, remaining < 0 ? nullptr : &time);
    })) < 0)
        return errno == EAGAIN ? None : osError();
    return newStructSequence(TYPE(struct_siginfo), { pyInt(info.si_signo), pyInt(info.si_code), pyInt(info.si_errno), pyInt(info.si_pid), pyInt(info.si_uid), pyInt(info.si_status), pyInt(info.si_band) });
}
DEF(signal, sigwaitinfo)(sigset_t mask) { return waitForSignal(mask, -1); }
DEF(signal, sigtimedwait)(sigset_t mask, JSValue seconds)
{
    Nanoseconds timeout = TRY(timeFromSeconds(seconds, Round::Ceiling));
    return timeout < 0 ? valueError("timeout must be non-negative") : waitForSignal(mask, timeout);
}
#endif
#if OS(LINUX)
DEF(signal, pidfd_send_signal)(int file, int signal, JSValue info, int flags) { return !isNone(info) ? typeError("siginfo must be None") : syscall(SYS_pidfd_send_signal, file, signal, nullptr, flags) < 0 ? osError() : noneIf(checkSignals()); }
#endif

// atexit

static PyList* exitCallbacks() { return asList(UNTIL(EndOfExitCallbacks, newList())); }
bool hasExitCallbacks() { return exitCallbacks()->size(); }
void runExitCallbacks()
{
    PoolScope poolScope;
    PyTuple* callbacks = exitCallbacks()->toTuple();
    for (JSValue callback : tidily(*callbacks)) {
        if (Values parts = asTuple(callback)->span(); !apply(parts[0], asTuple(parts[1])->span(), asOrNull<PyDict>(parts[2])))
            reportUnraisable("Exception ignored in atexit callback %R", parts[0]);
    }
    exitCallbacks()->resize(0);
}

PY_MODULE(atexit, "atexit")(PyModule*) { return true; }
DEF(atexit, register)(const Args& args)
{
    if (!args.size() || !isCallable(args[0]))
        return typeError(args.size() ? "the first argument must be callable" : "register() takes at least 1 argument (0 given)");
    exitCallbacks()->insert(0, tupleOf(args[0], newTuple(args.positional().subspan(1)), args.keywords ? TRY(args.keywordsAsDict()) : None));
    return args[0];
}
DEF(atexit, unregister)(JSValue function)
{
    PyList* callbacks = exitCallbacks();
    for (ssize i = callbacks->size() - 1; i >= 0; i = std::min(i, callbacks->size()) - 1) {
        JSValue callback = callbacks->at(i);
        if (!TRY(equals(function, asTuple(callback)->at(0))))
            continue;
        if (ssize found = std::find(callbacks->data(), callbacks->data() + callbacks->size(), callback) - callbacks->data(); found <= i && found < callbacks->size())
            callbacks->replace(i = found, found + 1, { });
    }
    return None;
}
DEF(atexit, _clear)() { return noneIf(exitCallbacks()->resize(0)); }
DEF(atexit, _run_exitfuncs)() { return runExitCallbacks(), None; }
DEF(atexit, _ncallbacks)() { return pyInt(exitCallbacks()->size()); }

#include "PySignal.inc"

} // namespace JSC::Py
