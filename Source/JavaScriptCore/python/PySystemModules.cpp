#include "config.h"
#include "PyCAPI.h"

#include "LLIntPCRanges.h"
#include "MachineContext.h"
#include "PyStringLib.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <syslog.h>
#include <termios.h>
#include <unistd.h>
#include <wtf/Condition.h>
#include <wtf/StackTrace.h>
#if OS(LINUX)
#include <sys/prctl.h>
#endif
#include <ifaddrs.h>
#include <wtf/CryptographicallyRandomNumber.h>
#if OS(LINUX)
#include <netpacket/packet.h>
#else
#include <net/if_dl.h>
#endif

namespace JSC::Py {

static JSValue noneOrError(int result) { return result < 0 ? osError() : None; }

// faulthandler

template<typename... Arguments> static void print(int fd, const char* text, Arguments... arguments)
{
    char buffer[600];
    IGNORE_WARNINGS_BEGIN("format-nonliteral") IGNORE_WARNINGS_BEGIN("format-security")
    std::ignore = write(fd, buffer, std::min<size_t>(snprintf(buffer, sizeof(buffer), text, arguments...), sizeof(buffer) - 1));
    IGNORE_WARNINGS_END IGNORE_WARNINGS_END
}
static void printASCII(int fd, StringView text)
{
    if (text.is8Bit() && text.length() <= 500 && text.containsOnly<isASCIIPrintable>())
        return void(std::ignore = write(fd, text.span8().data(), text.length()));
    for (int room = 500; char32_t c : text.codePoints()) {
        if (!room--)
            return print(fd, "...");
        print(fd, isASCIIPrintable(c) ? "%c" : c <= 0xff ? "\\x%02x" : c <= 0xffff ? "\\u%04x" : "\\U%08x", c);
    }
}

struct Dump {
    bool configure(auto& root, JSValue file, bool showsAllThreads, ssize limit)
    {
        if (!file || isNone(file))
            TRY_KEEPING(!isNone(file = TRY(sysAttr(ID(stderr)))) || runtimeError("sys.stderr is None"));
        JSValue number = !isInt(file) ? TRY(callMethod(file, ID(fileno))) : TRY(!file.isBoolean() || warn(ty().RuntimeWarning, STR("bool is used as a file descriptor"))) ? pyInt(TRY(toCInt(file))) : file;
        if (!isInt(number) || !(number = exactInt(number)).isInt32() || number.asInt32() < 0)
            return isInt(file) ? valueError("file is not a valid file descriptor") : runtimeError("file.fileno() is not a valid file descriptor");
        flushIgnoringErrors(root = file);
        *this = { &rt(), number.asInt32(), showsAllThreads, limit };
        return true;
    }
    void run(uint64_t current = currentThreadIdent(), bool interrupts = false, void* context = nullptr) const
    {
        InRuntime scope(runtime);
        ssize count = 0, depth = 0;
        auto visitThread = [&](uint64_t thread) {
            if (!allThreads ? thread != current : count++ >= maxThreads)
                return print(fd, count == maxThreads + 1 ? "\n...\n" : ""), false;
            char name[100] { };
            thread && pthread_getname_np(std::bit_cast<pthread_t>(thread), name, sizeof(name));
            print(fd, allThreads ? "%s%shread 0x%016llx%s%s%s (most recent call first):\n" : "Stack (most recent call first):\n", count > 1 ? "\n" : "", thread && thread == current ? "Current t" : "T", thread, *name ? " [" : "", name, *name ? "]" : "");
            print(fd, allThreads && thread && thread == current && isCollectingGarbage() ? "  Garbage-collecting\n" : "");
            return !(depth = 0);
        };
        auto visitFrame = [&](StringView file, int line, StringView name) {
            print(fd, "  File \""), printASCII(fd, file), print(fd, line < 0 ? "\", line ??? in " : "\", line %d in ", line), printASCII(fd, name), print(fd, line < 0 ? "\n  <invalid frame>\n" : "\n");
            return line >= 0 && ++depth < 100;
        };
        if (!interrupts || !visitStacksAtAnyTime(*runtime, context, { visitThread, visitFrame }))
            visitStacks({ visitThread, visitFrame });
    }
    void printNativeStack() const
    {
        void* stack[32];
        int count = std::size(stack);
        WTFGetBacktrace(stack, &count);
        print(fd, "Current thread's C stack trace (most recent call first):\n%s", count ? "" : "  <system returned no stack trace>\n");
        for (void* pc : std::span(stack, count)) {
            if (Dl_info info; dladdr(pc, &info) && info.dli_fname && *info.dli_fname)
                print(fd, "  Binary file \"%s\", at %s+0x%zx [%p]\n", info.dli_fname, info.dli_sname ?: "", static_cast<char*>(pc) - static_cast<char*>(info.dli_sname ? info.dli_saddr : info.dli_fbase), pc);
            else
                print(fd, "  Binary file '<unknown>' [%p]\n", pc);
        }
        print(fd, count == std::size(stack) ? "  <truncated rest of calls>\n" : "");
    }
    Runtime* runtime { nullptr };
    int fd { 2 };
    bool allThreads { true };
    ssize maxThreads { 100 };
};
void dumpTracebacks(Runtime& runtime) { Dump { &runtime }.run(); }
API(PyUnstable_DumpTraceback)(int file, PyThread* thread) { Dump { runtimeOf(thread), file, false }.run(identOf(thread)); }
API(PyUnstable_DumpTracebackThreads)(int file, Runtime* runtime, PyThread* thread, ssize limit) { Dump { runtime ?: thread ? runtimeOf(thread) : currentRuntime ?: mainRuntime, file, true, limit ?: 100 }.run(thread ? identOf(thread) : currentThreadIdent()); }
void dumpExtensionModules(int file, Runtime& runtime)
{
    InRuntime scope(&runtime);
    JSValue standard = TRY_VOID(identOf(runtime.thread) == currentThreadIdent() && isDict(orNone(runtime.modules)) ? runtime.sys.get() : nullptr)->get(ID(stdlib_module_names));
    int count = 0;
    for (auto [name, module] : asDict(runtime.modules)->borrowed()) {
        auto isPartOf = [&](SetEntry& entry, JSValue item = { }) { return (item = entry.key) && isStr(item) && view(asStr(name)).startsWith(view(asStr(item))) && (asStr(name)->length() == asStr(item)->length() || view(asStr(name))[asStr(item)->length()] == '.'); };
        if (isStr(name) && isExtensionModule(module) && !(standard && isFrozenSet(standard) && std::ranges::any_of(std::span(as<PySet>(standard)->table, as<PySet>(standard)->mask + 1), isPartOf)))
            print(file, count++ ? ", " : "\nExtension modules: "), printASCII(file, view(asStr(name)));
    }
    print(file, count ? " (total: %d)\n" : "", count);
}

static Lock dumpsLock;
static std::atomic<int> dumpingProcess;

struct SignalDump : Dump {
    static void handle(int, siginfo_t*, void*);
    int install(int signal, struct sigaction* old)
    {
        struct sigaction action { };
        action.sa_sigaction = handle;
        action.sa_flags = SA_SIGINFO | (fatalError ? SA_ONSTACK | SA_NODEFER : chains ? SA_NODEFER : SA_RESTART);
        return sigaction(signal, &action, old);
    }
    bool remove(int signal, Runtime* owner = nullptr) { return Locker { dumpsLock }, (!owner || owner == runtime) && std::exchange(runtime, nullptr) && !sigaction(signal, &previous, nullptr); }
    struct sigaction previous { };
    const char* fatalError { nullptr };
    bool chains { false }; // After a fatal error: shows the native stack.
};
static constinit SignalDump signalDumps[NSIG];
void SignalDump::handle(int signal, siginfo_t* info, void* context)
{
    SetForScope preserveErrno(errno, errno);
    bool isAlone = dumpingProcess.exchange(getpid()) != getpid();
    SignalDump self = signalDumps[signal];
    if (!self.runtime)
        return isAlone ? void(dumpingProcess = 0) : void(), void(::raise(signal));
    void* pc = MachineContext::instructionPointer(WTF::registersFromUContext(static_cast<ucontext_t*>(context)))->untaggedPtr();
    if (self.fatalError && (hasSeveralInterpreters || self.runtime->seesJavaScript) && info->si_code > 0 && (isJITPC(pc) || LLInt::isLLIntPC(pc)) && (self.previous.sa_flags & SA_SIGINFO))
        return isAlone ? void(dumpingProcess = 0) : void(), self.previous.sa_sigaction(signal, info, context); // WebAssembly traps this way.
    if (self.fatalError) {
        ::signal(signal, SIG_DFL);
        print(self.fd, "Fatal Python error: %s\n\n", self.fatalError);
    }
    if (isAlone)
        self.run(currentThreadIdent(), true, context), dumpingProcess = 0;
    if (self.fatalError && self.chains)
        print(self.fd, "\n"), self.printNativeStack();
    if (self.fatalError)
        dumpExtensionModules(self.fd, *self.runtime);
    if (self.fatalError || (self.chains && !sigaction(signal, &self.previous, nullptr)))
        ::raise(signal), self.install(signal, nullptr);
}
static Root<JSValue>& fileFor(int signal)
{
    static LazySlot slots[NSIG];
    return staticSlot(slots[signal]);
}
static JSValue dumpOn(int signal, JSValue file, bool allThreads, bool chains, ssize maxThreads, const char* fatalError)
{
    auto& dump = signalDumps[signal];
    Dump wanted;
    prepareToVisitStacks();
    TRY(wanted.configure(fileFor(signal), file, allThreads, maxThreads));
    Locker locker { dumpsLock };
    bool wasInstalled = std::exchange<Dump>(dump, wanted).runtime;
    std::tie(dump.chains, dump.fatalError) = std::tie(chains, fatalError);
    return wasInstalled || !dump.install(signal, &dump.previous) ? None : (dump.runtime = nullptr, locker.unlockEarly(), osError());
}
constexpr std::pair<int, const char*> fatalSignals[] = { { SIGBUS, "Bus error" }, { SIGILL, "Illegal instruction" }, { SIGFPE, "Floating-point exception" }, { SIGABRT, "Aborted" }, { SIGSEGV, "Segmentation fault" } };
static bool checkUserSignal(int signal)
{
    return std::ranges::contains(fatalSignals | std::views::keys, signal) ? runtimeError("signal %i cannot be registered, use enable() instead", signal) : isValidIndex(signal - 1, NSIG - 1) || valueError("signal number out of range");
}

PY_MODULE(faulthandler, "faulthandler")(PyModule*) { return true; }
DEF(faulthandler, enable)(JSValue file /* = JSValue() */, bool allThreads, bool showsNativeStack, ssize maxThreads)
{
    for (auto [signal, name] : fatalSignals)
        TRY(!!dumpOn(signal, file, allThreads, showsNativeStack, maxThreads, name));
    return None;
}
DEF(faulthandler, disable)() { return pyBool(!!std::ranges::count_if(fatalSignals | std::views::keys, [](int signal) { return fileFor(signal).clear(), signalDumps[signal].remove(signal); })); }
DEF(faulthandler, is_enabled)() { return pyBool(!!signalDumps[SIGSEGV].runtime); }
DEF(faulthandler, dump_traceback)(JSValue file /* = JSValue() */, bool allThreads, ssize maxThreads)
{
    Dump dump;
    return noneIf(dump.configure(file, file, allThreads, maxThreads) && (dump.run(), checkSignals()));
}
DEF(faulthandler, dump_c_stack)(JSValue file = { })
{
    Dump dump;
    return noneIf(dump.configure(file, file, false, 0) && (dump.printNativeStack(), checkSignals()));
}
static Lock watchdogLock;
static Condition watchdogCondition;
DEF(faulthandler, cancel_dump_traceback_later)()
{
    Locker locker { watchdogLock };
    if (auto isCancelled = std::exchange(rt().root->isWatchdogCancelled, nullptr))
        *isCancelled = true;
    watchdogCondition.notifyAll();
    return fileFor(0).clear(), None;
}
DEF(faulthandler, dump_traceback_later)(JSValue seconds, bool repeats, JSValue file /* = JSValue() */, bool exits, ssize maxThreads)
{
    Dump watchdogDump;
    long timeout = divideTime(TRY(timeFromSeconds(seconds)), 1000, Round::Up);
    TRY(timeout > 0 ? faulthandler_cancel_dump_traceback_later() && watchdogDump.configure(fileFor(0), file, true, maxThreads) : valueError("timeout must be greater than 0"));
    prepareToVisitStacks();
    RefPtr thread = Thread::tryCreate("faulthandler"_s, [=, isCancelled = rt().root->isWatchdogCancelled = Box<bool>::create(false)] {
        Locker locker { watchdogLock };
        do {
            TRY_VOID(!watchdogCondition.waitFor(watchdogLock, Seconds::fromMicroseconds(timeout), [&] { return *isCancelled; }));
            print(watchdogDump.fd, timeout % 1'000'000 ? "Timeout (%ld:%02ld:%02ld.%06ld)!\n" : "Timeout (%ld:%02ld:%02ld)!\n", timeout / 3600'000'000, timeout / 60'000'000 % 60, timeout / 1'000'000 % 60, timeout % 1'000'000);
            while (dumpingProcess.exchange(getpid()) == getpid())
                Thread::yield();
            watchdogDump.run(0, true), dumpingProcess = 0;
        } while (exits ? _exit(1), false : repeats);
    });
    return thread ? thread->detach(), None : runtimeError("unable to start watchdog thread");
}
DEF(faulthandler, register)(int signal, JSValue file /* = JSValue() */, bool allThreads, bool chains, ssize maxThreads) { return checkUserSignal(signal) ? dumpOn(signal, file, allThreads, chains, maxThreads, nullptr) : JSValue(); }
DEF(faulthandler, unregister)(int signal) { return checkUserSignal(signal) ? fileFor(signal).clear(), pyBool(signalDumps[signal].remove(signal)) : JSValue(); }
void stopHandlingFaults()
{
    if (fileFor(0))
        faulthandler_cancel_dump_traceback_later();
    for (bool areFatal : { false, true }) {
        for (int signal = 1; signal < NSIG; ++signal)
            signalDumps[signal].runtime == &rt() && !!signalDumps[signal].fatalError == areFatal && signalDumps[signal].remove(signal, &rt()) ? fileFor(signal).clear(), settle() : void();
    }
    while (hasSeveralInterpreters && dumpingProcess == getpid())
        Thread::yield();
}
static JSValue crashWith(int signal, const ScopedLambda<void()>& function)
{
    if (rlimit limit { }; !setrlimit(RLIMIT_CORE, &limit) && !signalDumps[signal].runtime)
        ::signal(signal, SIG_DFL);
    return function(), None;
}
static NEVER_INLINE void overflowStack(volatile char* previous)
{
    volatile char buffer[4096];
    if (buffer[0] = previous[0]; buffer[0])
        overflowStack(buffer);
    buffer[1] = 0;
}
DEF(faulthandler, _sigsegv)(bool releasesLock) { return crashWith(SIGSEGV, [&] { releasesLock ? allowingThreads([] { return ::raise(SIGSEGV); }) : ::raise(SIGSEGV); }); }
DEF(faulthandler, _fatal_error_c_thread)() { return crashWith(SIGABRT, [] { Thread::create(""_s, [&runtime = rt()] { fatalError("faulthandler_fatal_error_thread: in new thread", &runtime); })->waitForCompletion(); }); }
DEF(faulthandler, _sigabrt)() { return crashWith(SIGABRT, [] { abort(); }); }
DEF(faulthandler, _sigfpe)() { return crashWith(SIGFPE, [] { ::raise(SIGFPE); }); }
DEF(faulthandler, _stack_overflow)() { return crashWith(SIGSEGV, [] { overflowStack(std::string("1").data()); }); }

// termios

static JSValue termiosError() { return STATE(newExceptionType("termios.error")); }
static JSValue terminalCall(const auto& function) { return allowingThreads(function) == -1 ? raiseFromErrno(termiosError()) : None; }
PY_MACROS(addTermiosConstants, B0, B50, B75, B110, B134, B150, B200, B300, B600, B1200, B1800, B2400, B4800, B7200, B9600, B14400, B19200, B28800, B38400, B57600, B76800, B115200, B230400, B460800, B500000, B576000, B921600, B1000000,
    B1152000, B1500000, B2000000, B2500000, B3000000, B3500000, B4000000, CBAUDEX, TCSANOW, TCSADRAIN, TCSAFLUSH, TCIFLUSH, TCOFLUSH, TCIOFLUSH, TCOOFF, TCOON, TCIOFF, TCION, IGNBRK, BRKINT, IGNPAR, PARMRK,
    INPCK, ISTRIP, INLCR, IGNCR, ICRNL, IUCLC, IXON, IXANY, IXOFF, IMAXBEL, IUTF8, OPOST, OLCUC, ONLCR, OCRNL, ONOCR, ONLRET, OFILL, OFDEL, NLDLY, CRDLY, TABDLY, BSDLY, VTDLY, FFDLY, NL0, NL1, CR0, CR1, CR2,
    CR3, TAB0, TAB1, TAB2, TAB3, XTABS, BS0, BS1, VT0, VT1, FF0, FF1, CSIZE, CSTOPB, CREAD, PARENB, PARODD, HUPCL, CLOCAL, CIBAUD, CRTSCTS, CS5, CS6, CS7, CS8, ISIG, ICANON, XCASE, ECHO, ECHOE, ECHOK, ECHONL,
    ECHOCTL, ECHOPRT, ECHOKE, FLUSHO, NOFLSH, TOSTOP, PENDIN, IEXTEN, EXTPROC, VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, VSWTC, VSTART, VSTOP, VSUSP, VEOL, VREPRINT, VDISCARD, VWERASE, VLNEXT, VEOL2,
    CBAUD, CDSUSP, CEOF, CEOL, CEOT, CERASE, CFLUSH, CINTR, CKILL, CLNEXT, CQUIT, CRPRNT, CSTART, CSTOP, CSUSP, CWERASE, EXTA, EXTB, FIOASYNC, FIOCLEX, FIONBIO, FIONCLEX, FIONREAD, IOCSIZE_MASK, IOCSIZE_SHIFT,
    NCCS, N_MOUSE, N_PPP, N_SLIP, N_STRIP, N_TTY, TCFLSH, TCGETA, TCGETS, TCSBRK, TCSBRKP, TCSETA, TCSETAF, TCSETAW, TCSETS, TCSETSF, TCSETSW, TCXONC, TIOCCONS, TIOCEXCL, TIOCGETD, TIOCGICOUNT, TIOCGLCKTRMIOS,
    TIOCGPGRP, TIOCGSERIAL, TIOCGSOFTCAR, TIOCGWINSZ, TIOCINQ, TIOCLINUX, TIOCMBIC, TIOCMBIS, TIOCMGET, TIOCMIWAIT, TIOCMSET, TIOCM_CAR, TIOCM_CD, TIOCM_CTS, TIOCM_DSR, TIOCM_DTR, TIOCM_LE, TIOCM_RI, TIOCM_RNG,
    TIOCM_RTS, TIOCM_SR, TIOCM_ST, TIOCNOTTY, TIOCNXCL, TIOCOUTQ, TIOCPKT, TIOCPKT_DATA, TIOCPKT_DOSTOP, TIOCPKT_FLUSHREAD, TIOCPKT_FLUSHWRITE, TIOCPKT_NOSTOP, TIOCPKT_START, TIOCPKT_STOP, TIOCSCTTY,
    TIOCSERCONFIG, TIOCSERGETLSR, TIOCSERGETMULTI, TIOCSERGSTRUCT, TIOCSERGWILD, TIOCSERSETMULTI, TIOCSERSWILD, TIOCSER_TEMT, TIOCSETD, TIOCSLCKTRMIOS, TIOCSPGRP, TIOCSSERIAL, TIOCSSOFTCAR, TIOCSTI, TIOCSWINSZ,
    _POSIX_VDISABLE, TCSASOFT, OXTABS, ONOEOT, NL2, NL3, CIGNORE, CRTS_IFLOW, CDTR_IFLOW, CDSR_OFLOW, CCTS_OFLOW, CCAR_OFLOW, MDMBUF, ALTWERASE, NOKERNINFO, VSTATUS, VDSUSP, CDEL, CEOL2, CESC, CNUL, COMMON,
    CSWTCH, INIT_C_CC, NSWTCH, TIOCGSIZE, TIOCSSIZE, TIOCTTYGSTRUCT)
PY_MODULE(termios, "termios")(PyModule* module)
{
#if OS(LINUX)
    addConstants(module, "VSWTCH,NCC",
        { 7, 8 });
#endif
    return module->add("error", termiosError()) && addTermiosConstants(module->dict);
}
DEF(termios, tcgetattr)(FileDescriptor fd)
{
    termios mode { };
    TRY(!!terminalCall([&] { return tcgetattr(fd, &mode); }));
    PyList* characters = newList();
    for (int i = 0; i < NCCS; ++i)
        characters->append(!(mode.c_lflag & ICANON) && (i == VMIN || i == VTIME) ? pyInt(mode.c_cc[i]) : newBytes(Bytes(mode.c_cc + i, 1)));
    return listOf(pyInt(mode.c_iflag), pyInt(mode.c_oflag), pyInt(mode.c_cflag), pyInt(mode.c_lflag), pyInt(cfgetispeed(&mode)), pyInt(cfgetospeed(&mode)), characters);
}
DEF(termios, tcsetattr)(FileDescriptor fd, int when, JSValue value)
{
    PyTuple* attributes = TRY(givesList(value) && asList(value)->size() == 7 ? asList(value)->toTuple() : typeError("tcsetattr, arg 3: must be 7 element list"));
    termios mode;
    tcflag_t input, output;
    TRY(!!terminalCall([&] { return tcgetattr(fd, &mode); }));
    for (int i = 0; tcflag_t* flag : { &mode.c_iflag, &mode.c_oflag, &mode.c_cflag, &mode.c_lflag, &input, &output })
        *flag = TRY(toInt64(attributes->at(i++)));
    TRY_KEEPING((givesList(value = attributes->at(6)) && asList(value)->size() == NCCS) || typeError("tcsetattr: attributes[6] must be %d element list", NCCS));
    for (int i = 0; JSValue item : asList(value)->span())
        mode.c_cc[i++] = TRY(isBytes(item) && asBytesObject(item)->size() == 1 ? *asBytesObject(item)->data() : isInt(item) ? toInt64(item) : typeError("tcsetattr: elements of attributes must be bytes objects of length 1 or integers"));
    return terminalCall([&] { return cfsetispeed(&mode, input) ?: cfsetospeed(&mode, output) ?: tcsetattr(fd, when, &mode); });
}
DEF(termios, tcsendbreak)(FileDescriptor fd, int duration) { return terminalCall([&] { return tcsendbreak(fd, duration); }); }
DEF(termios, tcdrain)(FileDescriptor fd) { return terminalCall([&] { return tcdrain(fd); }); }
DEF(termios, tcflush)(FileDescriptor fd, int queue) { return terminalCall([&] { return tcflush(fd, queue); }); }
DEF(termios, tcflow)(FileDescriptor fd, int action) { return terminalCall([&] { return tcflow(fd, action); }); }
DEF(termios, tcgetwinsize)(FileDescriptor fd)
{
    winsize size;
    return terminalCall([&] { return ioctl(fd, TIOCGWINSZ, &size); }) ? tupleOf(pyInt(size.ws_row), pyInt(size.ws_col)) : nullptr;
}
DEF(termios, tcsetwinsize)(FileDescriptor fd, JSValue value)
{
    TRY((isSequence(value) && sequenceLength(value) == 2) || typeError("tcsetwinsize, arg 2: must be a two-item sequence"));
    int64_t rows = TRY(toInt64(TRY(sequenceItem(value, 0)))), columns = TRY(toInt64(TRY(sequenceItem(value, 1))));
    winsize size;
    TRY(!!terminalCall([&] { return ioctl(fd, TIOCGWINSZ, &size); }));
    return (size.ws_row = rows) == rows && (size.ws_col = columns) == columns ? terminalCall([&] { return ioctl(fd, TIOCSWINSZ, &size); }) : overflowError("winsize value(s) out of range.");
}

// mmap

enum Access { ACCESS_DEFAULT, ACCESS_READ, ACCESS_WRITE, ACCESS_COPY };
struct PyMmap : PyObject {
    PY_CELL(PyMmap, PyObject)
    void willDie() { release(); }
    void release()
    {
        close(std::exchange(fd, -1));
        if (data)
            munmap(std::exchange(data, nullptr), size);
    }
    bool isOpen() { return data || valueError("mmap closed or invalid"); }
    bool allowsWriting() { return access != ACCESS_READ || typeError("mmap can't modify a readonly memory map."); }
    bool isWritable() { return isOpen() && allowsWriting(); }
    bool isExported() { return !holdsWithoutLoans([&, old = data] { return !exports && data == old; }); }
    ssize remaining() { return std::max<ssize>(size - position, 0); }
    uint8_t* advance(ssize count) { return data + std::exchange(position, position + count); }
    uint8_t* at(ssize index) { return TRY(isOpen()) && isValidIndex(index, size) ? data + index : indexError("mmap index out of range"); }
    JSValue find(Bytes needle, JSValue startValue, JSValue endValue, StringLib::Direction direction)
    {
        ssize start = TRY(isOpen()) && isNone(startValue) ? position : TRY(toInt64(startValue, "ssize_t")), end = isNone(startValue) || isNone(endValue) ? size : TRY(toInt64(endValue, "ssize_t"));
        adjustIndices(start, end, size);
        ssize found = TRY(isOpen()) && end < start ? -1 : direction == StringLib::Forward ? textOf(Bytes(data + start, end - start)).find(textOf(needle)) : textOf(Bytes(data + start, end - start)).rfind(textOf(needle));
        return pyInt(found < 0 ? found : found + start);
    }
    uint8_t* data { nullptr };
    ssize size { 0 };
    ssize position { 0 };
    ssize offset { 0 };
    ssize exports { 0 };
    int fd { -1 };
    int flags { 0 };
    int access { 0 };
    bool tracksFile { true };
};
PY_TYPE(mmap, "mmap.mmap", PyMmap, object)
NEW(mmap, "ParseKeywords:function(fileno, length, flags=MAP_SHARED, prot=3, access=0, offset=0, *, trackfd=True)")(PyType* type, int fd, ssize size, int flags, int protection, int access, ssize offset, bool tracksFile)
{
    TRY((size >= 0 && offset >= 0) || overflowError("memory mapped %s must be positive", size < 0 ? "length" : "offset"));
    TRY(access && (flags != MAP_SHARED || protection != 3) ? valueError("mmap can't specify both access and flags, prot.") : isValidIndex(access, 4) || valueError("mmap invalid access parameter."));
    if (access)
        std::tie(flags, protection) = std::pair { access == ACCESS_COPY ? MAP_PRIVATE : MAP_SHARED, access == ACCESS_READ ? PROT_READ : protection };
    else if (~protection & 3)
        access = protection & PROT_WRITE ? ACCESS_WRITE : ACCESS_READ;
    TRY(AUDIT("mmap.__new__", pyInt(fd), pyInt(size), pyInt(access), pyInt(offset)));
#if OS(DARWIN)
    fcntl(fd, F_FULLFSYNC);
#endif
    if (struct stat status; !fstat(fd, &status) && S_ISREG(status.st_mode)) {
        TRY(size ? status.st_size - offset >= size || valueError("mmap length is greater than file size") : offset < status.st_size || valueError(status.st_size ? "mmap offset is greater than file size" : "cannot mmap an empty file"));
        size = size ?: status.st_size - offset;
    }
    auto* self = make<PyMmap>(type);
    std::tie(self->size, self->offset, self->flags, self->access, self->tracksFile) = std::tie(size, offset, flags |= fd == -1 ? MAP_ANONYMOUS : 0, access, tracksFile);
    TRY(fd == -1 || !tracksFile || (self->fd = TRY(retryingCall([&] { return fcntl(fd, F_DUPFD_CLOEXEC, 0); }))) >= 0 || osError());
    void* data = mmap(nullptr, size, protection, flags, fd, offset);
    vm().heap.deprecatedReportExtraMemory(std::min<ssize>(size, 16 * MB));
    return data == MAP_FAILED ? osError() : (self->data = static_cast<uint8_t*>(data), self);
}
USE_SLOT(mmap, tp_getattro, genericGetAttr)
SLOT(mmap, tp_repr)(PyMmap* self)
{
    return format(self->data ? "<%s closed=False, access=ACCESS_%s, length=%zd, pos=%zd, offset=%zd>" : "<%s closed=True>", self, std::array { "DEFAULT", "READ", "WRITE", "COPY" }[self->access], self->size, self->position, self->offset);
}
SLOT(mmap, bf_getbuffer)(PyMmap* self, Buffer& buffer, int flags) { return self->isOpen() && buffer.fill(self, self->data, self->size, self->access == ACCESS_READ, flags) && ++self->exports; }
SLOT(mmap, bf_releasebuffer)(PyMmap* self, Buffer&) { --self->exports; }
SLOT(mmap, mp_length)(PyMmap* self) { return self->isOpen() ? Size(self->size) : std::nullopt; }
USE_SLOT(mmap, sq_length, mmap_mp_length)
SLOT(mmap, sq_item)(PyMmap* self, ssize index) { return newBytes(Bytes(TRY(self->at(index)), 1)); }
SLOT(mmap, sq_ass_item)(PyMmap* self, ssize index, JSValue value)
{
    TRY(self->at(index) && (!value ? typeError("mmap object doesn't support item deletion") : isBytes(value) && asBytesObject(value)->size() == 1 ? self->isWritable() : indexError("mmap assignment must be length-1 bytes()")));
    return self->data[index] = *asBytesObject(value)->data(), true;
}
SLOT(mmap, mp_subscript)(PyMmap* self, JSValue key)
{
    if (ssize index; TRY(self->isOpen()) && hasIndex(key))
        return index = TRY(toSize(key, ty().IndexError)), pyInt(*TRY(self->at(index + (index < 0) * self->size)));
    auto range = TRY(isSlice(key) ? as<PySlice>(key)->unpack() : typeError("mmap indices must be integers"));
    PyBytes* result = TRY(self->isOpen() ? newBytes(range.adjust(self->size)) : nullptr);
    for (ssize i = 0; i < result->size(); ++i)
        result->data()[i] = self->data[range.start + i * range.step];
    return result;
}
SLOT(mmap, mp_ass_subscript)(PyMmap* self, JSValue key, JSValue value)
{
    if (TRY(self->allowsWriting()) && hasIndex(key)) {
        ssize index = TRY(toSize(key, ty().IndexError));
        ssize byte = TRY(value && hasIndex(value) ? toSize(value, ty().TypeError) : typeError(value ? "mmap item value must be an int" : "mmap doesn't support item deletion"));
        return *TRY(isValidIndex(byte, 256) ? self->at(index + (index < 0) * self->size) : valueError("mmap item value must be in range(0, 256)")) = byte, true;
    }
    auto range = TRY(isSlice(key) ? as<PySlice>(key)->unpack() : typeError("mmap indices must be integer"));
    Buffer buffer;
    TRY(value ? buffer.acquire(value) && self->isOpen() && (buffer.length == range.adjust(self->size) || indexError("mmap slice assignment is wrong size")) : typeError("mmap object doesn't support slice deletion"));
    for (ssize i = 0; range.step != 1 && i < buffer.length; ++i)
        self->data[range.start + i * range.step] = buffer.data[i];
    return range.step != 1 || memmove(self->data + range.start, buffer.data, buffer.length);
}
DEF(mmap, close)(PyMmap* self) { return self->isExported() ? bufferError("cannot close exported pointers exist") : (self->release(), None); }
DEF(mmap, find)(PyMmap* self, Buffer& needle, JSValue start, JSValue end) { return self->find(needle.span(), start, end, StringLib::Forward); }
DEF(mmap, rfind)(PyMmap* self, Buffer& needle, JSValue start, JSValue end) { return self->find(needle.span(), start, end, StringLib::Backward); }
DEF(mmap, flush)(PyMmap* self, ssize offset, ssize size, int flags)
{
    TRY(self->isOpen() && ((offset >= 0 && isValidIndex(size = size == -1 ? self->size - offset : size, std::max<ssize>(self->size - offset + 1, 0))) || valueError("flush values out of range")));
    return self->access & 1 ? None : noneOrError(msync(self->data + offset, size, flags ?: MS_SYNC));
}
DEF(mmap, madvise)(PyMmap* self, int option, ssize start, JSValue lengthValue)
{
    ssize length = TRY(self->isOpen()) && isNone(lengthValue) ? self->size : TRY(toInt64(lengthValue, "ssize_t"));
    TRY(!isValidIndex(start, self->size) ? valueError("madvise start out of bounds") : length < 0 ? valueError("madvise length invalid") : ssizeMax - start < length ? overflowError("madvise length too large") : self->isOpen());
    return noneOrError(madvise(self->data + start, std::min(length, self->size - start), option));
}
DEF(mmap, move)(PyMmap* self, ssize to, ssize from, ssize count)
{
    return TRY(self->isWritable()) && (to | from | count) >= 0 && self->size - std::max(to, from) >= count ? noneIf(memmove(self->data + to, self->data + from, count)) : valueError("source, destination, or count out of range");
}
DEF(mmap, read)(PyMmap* self, SizeOrNone count = -1) { return count = std::min<size_t>(+count, self->remaining()), self->isOpen() ? newBytes(Bytes(self->advance(count), +count)) : nullptr; }
DEF(mmap, read_byte)(PyMmap* self) { return TRY(self->isOpen()) && self->remaining() ? pyInt(*self->advance(1)) : valueError("read byte out of range"); }
DEF(mmap, readline)(PyMmap* self) { return self->isOpen() ? mmap_read(self, textOf(Bytes(self->advance(0), self->remaining())).find('\n') + 1 ?: -1) : JSValue(); }
#if OS(LINUX)
DEF(mmap, resize)(PyMmap* self, ssize size)
{
    TRY(self->isOpen() && (self->isExported() ? bufferError("mmap can't resize with extant buffers exported.") : !self->tracksFile ? valueError("mmap can't resize with trackfd=False.")
        : self->access & 1 ? typeError("mmap can't resize a readonly or copy-on-write memory map.") : size < 0 || ssizeMax - size < self->offset ? valueError("new size out of range")
        : self->fd != -1 || (self->flags & MAP_PRIVATE) || size <= self->size || valueError("mmap: can't expand a shared anonymous mapping")));
    void* data = self->fd != -1 && ftruncate(self->fd, self->offset + size) ? MAP_FAILED : mremap(self->data, self->size, size, MREMAP_MAYMOVE);
    return data == MAP_FAILED ? osError() : (self->data = static_cast<uint8_t*>(data), self->size = size, None);
}
DEF(mmap, set_name)(PyMmap* self, const CString& name)
{
    TRY(name.length() > 66 ? valueError("name is too long") : (self->flags & MAP_ANONYMOUS) || valueError("Cannot set annotation on non-anonymous mappings"));
    return noneOrError(rt().config.devMode ? prctl(0x53564d41 /* PR_SET_VMA */, 0, self->data, self->size, std::string("cpython:mmap:").append(name).c_str()) : 0);
}
#else
DEF(mmap, set_name)(PyMmap*, const CString&) { return notImplementedError("Annotation of mmap is not supported on this platform"); }
#endif
DEF(mmap, seek)(PyMmap* self, ssize distance, int whence)
{
    size_t position = TRY(self->isOpen() && (isValidIndex(whence, 3) || valueError("unknown seek type"))) * static_cast<size_t>(distance) + std::array<ssize, 3> { 0, self->position, self->size }[whence];
    return isValidIndex(position, self->size + 1) ? pyInt(self->position = position) : valueError("seek out of range");
}
DEF(mmap, seekable)(JSValue) { return True; }
DEF(mmap, size)(PyMmap* self)
{
    struct stat status;
    return TRY(self->isOpen()) && self->fd != -1 ? (fstat(self->fd, &status) ? osError() : pyInt(status.st_size)) : self->tracksFile ? pyInt(self->size) : valueError("can't get size with trackfd=False");
}
DEF(mmap, tell)(PyMmap* self) { return self->isOpen() ? pyInt(self->position) : JSValue(); }
DEF(mmap, write)(PyMmap* self, Buffer& data) { return TRY(self->isWritable()) && self->size - self->position >= data.length ? memmove(self->advance(data.length), data.data, data.length), pyInt(data.length) : valueError("data out of range"); }
DEF(mmap, write_byte)(PyMmap* self, uint8_t byte) { return TRY(self->isWritable()) && self->remaining() ? *self->advance(1) = byte, None : valueError("write byte out of range"); }
DEF(mmap, __enter__)(PyMmap* self) { return self->isOpen() ? self : nullptr; }
DEF(mmap, __exit__)(PyMmap* self, JSValue, JSValue, JSValue) { return mmap_close(self); }
GETTER(mmap, closed)(PyMmap* self) { return pyBool(!self->data); }
PY_MACROS(addMmapConstants, PROT_EXEC, PROT_READ, PROT_WRITE, MAP_SHARED, MAP_PRIVATE, MAP_DENYWRITE, MAP_EXECUTABLE, MAP_ANON, MAP_ANONYMOUS, MAP_POPULATE, MAP_STACK, MAP_NORESERVE, MAP_32BIT, MS_INVALIDATE,
    MS_ASYNC, MS_SYNC, MADV_NORMAL, MADV_RANDOM, MADV_SEQUENTIAL, MADV_WILLNEED, MADV_DONTNEED, MADV_REMOVE, MADV_DONTFORK, MADV_DOFORK, MADV_HWPOISON, MADV_MERGEABLE, MADV_UNMERGEABLE, MADV_HUGEPAGE,
    MADV_NOHUGEPAGE, MADV_DONTDUMP, MADV_DODUMP, MADV_FREE, MAP_ALIGNED_SUPER, MAP_CONCEAL, MAP_NOEXTEND, MAP_HASSEMAPHORE, MAP_NOCACHE, MAP_JIT, MAP_RESILIENT_CODESIGN, MAP_RESILIENT_MEDIA,
    MAP_TRANSLATED_ALLOW_EXECUTE, MAP_UNIX03, MAP_TPRO, MADV_SOFT_OFFLINE, MADV_NOSYNC, MADV_AUTOSYNC, MADV_NOCORE, MADV_CORE, MADV_PROTECT, MADV_FREE_REUSABLE, MADV_FREE_REUSE)
PY_MODULE(mmaps, "mmap")(PyModule* module)
{
    return module->add("error", ty().OSError) && module->add(TYPE(mmap)) && addMmapConstants(module->dict) && module->add("PAGESIZE", pageSize()) && module->add("ALLOCATIONGRANULARITY", pageSize())
        && ADD_CONSTANTS(module, ACCESS_DEFAULT, ACCESS_READ, ACCESS_WRITE, ACCESS_COPY);
}

// syslog

PY_STATIC(logIdentity)
PY_MACROS(addSyslogConstants, LOG_EMERG, LOG_ALERT, LOG_CRIT, LOG_ERR, LOG_WARNING, LOG_NOTICE, LOG_INFO, LOG_DEBUG, LOG_PID, LOG_CONS, LOG_NDELAY, LOG_ODELAY, LOG_NOWAIT, LOG_PERROR, LOG_KERN, LOG_USER,
    LOG_MAIL, LOG_DAEMON, LOG_AUTH, LOG_LPR, LOG_LOCAL0, LOG_LOCAL1, LOG_LOCAL2, LOG_LOCAL3, LOG_LOCAL4, LOG_LOCAL5, LOG_LOCAL6, LOG_LOCAL7, LOG_SYSLOG, LOG_CRON, LOG_UUCP, LOG_NEWS, LOG_AUTHPRIV, LOG_FTP,
    LOG_NETINFO, LOG_REMOTEAUTH, LOG_INSTALL, LOG_RAS, LOG_LAUNCHD)
PY_MODULE(syslog, "syslog")(PyModule* module) { return addSyslogConstants(module->dict); }
static std::atomic<bool> isLogOpen;
DEF(syslog, openlog)(StrObject given, long options, long facility)
{
    JSValue identity = given;
    TRY(isMainInterpreter() || runtimeError("subinterpreter can't use syslog.openlog()"));
    if (JSValue argv = rt().sys->get(ID(argv)); !identity && argv && isList(argv) && asList(argv)->size() && isStr(argv = asList(argv)->at(0)) && Str(argv).size())
        identity = Str(argv).substring(Str(argv).reverseFind('/') + 1);
    PyBytes* bytes = identity ? TRY(encodeUTF8(identity)) : nullptr;
    TRY(AUDIT("syslog.openlog", orNone(identity), pyInt(options), pyInt(facility)));
    openlog(bytes ? bytes->chars() : nullptr, options, facility);
    return isLogOpen = true, logIdentity() = tupleOf(orNone(bytes), orNone(identity)), None;
}
DEF(syslog, closelog)() { return TRY(isMainInterpreter() ? AUDIT("syslog.closelog") : runtimeError("subinterpreter can't use syslog.closelog()")) && isLogOpen.exchange(false) ? closelog(), logIdentity().clear(), None : None; }
DEF(syslog, syslog, "(*args)")(Values args)
{
    int priority = LOG_INFO;
    CString message;
    TRY(args.size() == 1 ? parseTuple("syslog", args, 1, message) : args.size() == 2 ? parseTuple("syslog", args, 2, priority, message) : typeError("syslog.syslog requires 1 to 2 arguments"));
    TRY(AUDIT("syslog.syslog", pyInt(priority), args.back()));
    TRY(isLogOpen || (isMainInterpreter() ? syslog_openlog({ }, 0, LOG_USER) : runtimeError("subinterpreter can't use syslog.syslog() until the syslog is opened by the main interpreter")));
    return syslog(priority, "%s", message.data()), None;
}
DEF(syslog, setlogmask)(long mask) { return AUDIT("syslog.setlogmask", pyInt(mask)) ? pyInt(setlogmask(mask)) : JSValue(); }
DEF(syslog, LOG_MASK)(long priority) { return pyInt(LOG_MASK(priority)); }
DEF(syslog, LOG_UPTO)(long priority) { return pyInt(LOG_UPTO(priority)); }

// _multiprocessing, _posixshmem

struct PySemLock : PyObject {
    PY_CELL(PySemLock, PyObject)
    PY_FIELDS(JSValue, name)
    void willDie() { sem_close(semaphore()); }
    static JSValue create(PyType* type, sem_t* handle, int kind, int maxValue, const char* name)
    {
        auto* self = TRY(handle == SEM_FAILED ? osError() : make<PySemLock>(type));
        std::tie(self->handle, self->kind, self->maxValue, self->name) = std::tuple { std::bit_cast<uint64_t>(handle), kind, maxValue, newStrOrNone(name) };
        return self;
    }
    sem_t* semaphore() { return std::bit_cast<sem_t*>(handle); }
    bool isMine() { return count > 0 && owner == currentThreadIdent(); }
    int wait(const Deadline& deadline)
    {
#if !OS(DARWIN)
        auto [seconds, rest] = std::div(deadline.remaining() + WallTime::now().secondsSinceEpoch().nanosecondsAs<long>(), 1'000'000'000L);
        timespec time { seconds, rest };
        return deadline.time < 0 ? sem_wait(semaphore()) : sem_timedwait(semaphore(), &time);
#else
        for (unsigned delay = 0; deadline.time >= 0; delay = std::min(delay + 1000, 20000u)) {
            if (int result = sem_trywait(semaphore()); !result || errno != EAGAIN || !deadline.remaining() || usleep(delay))
                return result;
        }
        return sem_wait(semaphore());
#endif
    }
    std::optional<int> value()
    {
#if !OS(DARWIN)
        int result;
        return sem_getvalue(semaphore(), &result) ? osError() : std::optional(std::max(result, 0));
#else
        return !sem_trywait(semaphore()) && !sem_post(semaphore());
#endif
    }
    uint64_t handle;
    uint64_t owner { 0 };
    int count { 0 };
    int kind; // 0: a recursive lock.
    int maxValue;
};
PY_TYPE(SemLock, "_multiprocessing.SemLock", PySemLock, object)
USE_SLOT(SemLock, tp_getattro, genericGetAttr)
USE_SLOT(SemLock, tp_setattro, genericSetAttr)
CONSTANT(SemLock, SEM_VALUE_MAX, pyInt(std::min<unsigned>(SEM_VALUE_MAX, INT_MAX)))
MEMBER(SemLock, handle, handle)
MEMBER(SemLock, kind, kind)
MEMBER(SemLock, maxvalue, maxValue)
MEMBER(SemLock, name, name)
NEW(SemLock, "(kind, value, maxvalue, name, unlink)")(PyType* type, int kind, int value, int maxValue, const CString& name, bool unlinks)
{
    JSValue self = TRY(kind & ~1 ? valueError("unrecognized kind") : PySemLock::create(type, sem_open(name, O_CREAT | O_EXCL, 0600, value), kind, maxValue, unlinks ? nullptr : name.data()));
    return unlinks && sem_unlink(name) ? osError() : self;
}
CLASSMETHOD(SemLock, _rebuild, "ParseTuple:(handle, kind, maxvalue, name, /)")(PyType* type, Masked<uint64_t> handle, int kind, int maxValue, std::optional<CString> name) { return PySemLock::create(type, name ? sem_open(*name, 0) : std::bit_cast<sem_t*>(+handle), kind, maxValue, name.value_or(nullptr)); }
DEF(SemLock, acquire)(PySemLock* self, bool blocks, JSValue timeout)
{
    if (self->kind || !self->isMine()) {
        Deadline deadline = isNone(timeout) ? -1 : clampTo<int64_t>(TRY(toDouble(timeout)) * 1e9, 0, 1LL << 62);
        if (sem_trywait(self->semaphore()) && (errno != EAGAIN || !blocks || TRY(retryingCall([&] { return self->wait(deadline); }))))
            return errno == EAGAIN || errno == ETIMEDOUT ? False : osError();
    }
    self->owner = currentThreadIdent();
    return ++self->count, True;
}
DEF(SemLock, release)(PySemLock* self)
{
    TRY(self->kind ? TRY(self->value()) < self->maxValue || valueError("semaphore or lock released too many times") : self->isMine() || raise(ty().AssertionError, "attempt to release recursive lock not owned by thread"));
    return (self->kind || self->count == 1) && sem_post(self->semaphore()) ? osError() : (--self->count, None);
}
DEF(SemLock, __enter__)(PySemLock* self) { return SemLock_acquire(self, true, None); }
DEF(SemLock, __exit__)(PySemLock* self, JSValue, JSValue, JSValue) { return SemLock_release(self); }
DEF(SemLock, _count)(PySemLock* self) { return pyInt(self->count); }
DEF(SemLock, _is_mine)(PySemLock* self) { return pyBool(self->isMine()); }
DEF(SemLock, _get_value)(PySemLock* self) { return isDarwin() ? raiseObject(ty().NotImplementedError) : pyInt(TRY(self->value())); }
DEF(SemLock, _is_zero)(PySemLock* self) { return pyBool(!TRY(self->value())); }
DEF(SemLock, _after_fork)(PySemLock* self) { return self->count = 0, None; }
PY_MODULE(multiprocessing, "_multiprocessing")(PyModule* module)
{
    PyDict* flags = newDict();
    return module->add(TYPE(SemLock)) && flags->set(ID(HAVE_SEM_OPEN), pyInt(1)) && flags->set(isDarwin() ? ID(HAVE_BROKEN_SEM_GETVALUE) : ID(HAVE_SEM_TIMEDWAIT), pyInt(1)) && module->add("flags", flags);
}
DEF(multiprocessing, sem_unlink)(const CString& name) { return noneOrError(sem_unlink(name)); }
#if OS(LINUX)
static int withSharedFile(std::string_view name, int ifInvalid, int error, int reportedAs, const auto& function)
{
    name.remove_prefix(std::min(name.find_first_not_of('/'), name.size()));
    if (bool isInvalid = name.empty() || name.contains('/'); isInvalid || name.size() > NAME_MAX)
        return errno = ifInvalid ?: isInvalid ? EINVAL : ENAMETOOLONG, -1;
    int result = function(std::string("/dev/shm/").append(name).c_str());
    return errno = errno == error ? reportedAs : errno, result;
}
static int shm_open(const char* name, int flags, int mode) { return withSharedFile(name, 0, EISDIR, EINVAL, [&](const char* path) { return open(path, flags | O_NOFOLLOW | O_CLOEXEC, mode); }); }
static int shm_unlink(const char* name) { return withSharedFile(name, ENOENT, EPERM, EACCES, unlink); }
#endif
PY_MODULE(posixshmem, "_posixshmem")(PyModule*) { return true; }
DEF(posixshmem, shm_open)(StrObject path, int flags, int mode) { return (flags = shm_open(TRY(utf8WithoutNulls(path)), flags, mode)) < 0 ? osError(path) : pyInt(flags); }
DEF(posixshmem, shm_unlink)(JSValue path) { return shm_unlink(TRY(isStr(path) ? utf8WithoutNulls(path) : typeError("shm_unlink() argument must be str, not %T", path))) ? osError(path) : None; }

// _uuid

static uint64_t hardwareAddress()
{
    uint64_t result = 0;
    ifaddrs* all = nullptr;
    getifaddrs(&all);
    for (ifaddrs* entry = all; entry && !result; entry = entry->ifa_next) {
#if OS(LINUX)
        if (auto* link = reinterpret_cast<sockaddr_ll*>(entry->ifa_addr); link && link->sll_family == AF_PACKET && link->sll_halen == 6)
            memcpy(&result, link->sll_addr, 6);
#else
        if (auto* link = reinterpret_cast<sockaddr_dl*>(entry->ifa_addr); link && link->sdl_family == AF_LINK && link->sdl_alen == 6)
            memcpy(&result, LLADDR(link), 6);
#endif
    }
    freeifaddrs(all);
    return result ?: cryptographicallyRandomNumber<uint64_t>() | 1;
}
DEF(uuid, generate_time_safe)()
{
    static Lock lock;
    static uint64_t node = hardwareAddress(), last, sequence;
    static pid_t process;
    Locker locker(lock);
    if (std::exchange(process, getpid()) != process)
        sequence = cryptographicallyRandomNumber<uint32_t>();
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    last = std::max<uint64_t>(last + 1, now.tv_sec * 10'000'000 + now.tv_nsec / 100 + 0x1b21dd213814000);
    uint64_t halves[] = { std::byteswap(last << 32 | (last >> 16 & 0xffff0000) | last >> 48 | 0x1000), node << 16 | (sequence & 0xff3f) | 0x80 };
    return tupleOf(newBytes(asByteSpan(halves)), pyInt(-1));
}
PY_MODULE(uuid, "_uuid")(PyModule* module) { return module->add("has_uuid_generate_time_safe", 1) && module->add("has_stable_extractable_node", 0); }

// _scproxy

#if OS(DARWIN)
struct ProxySettings {
    template<typename Result> static Result call(const char* name, auto... arguments)
    {
        static void* library = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_LAZY);
        if constexpr (sizeof...(arguments))
            return reinterpret_cast<Result (*)(decltype(arguments)...)>(dlsym(library, name))(arguments...);
        else
            return *static_cast<Result*>(dlsym(library, name));
    }
    static JSValue toStr(void* string)
    {
        std::string text(call<long>("CFStringGetLength", string) * 4 + 1, 0);
        return call<bool>("CFStringGetCString", string, text.data(), text.size(), 0x08000100) ? decodeUTF8(bytesOf(text.c_str())) : None;
    }
    ~ProxySettings() { all ? call<void>("CFRelease", all) : void(); }
    void* get(const std::string& name) { return call<void*>("CFDictionaryGetValue", all, call<void*>(("kSCPropNetProxies" + name).c_str())); }
    std::optional<int> number(const std::string& name)
    {
        int result;
        return call<bool>("CFNumberGetValue", TRY(get(name)), 3L, &result), result;
    }
    void* all { call<void*>("SCDynamicStoreCopyProxies", nullptr) };
};
PY_MODULE(scproxy, "_scproxy")(PyModule*) { return true; }
DEF(scproxy, _get_proxy_settings, "()")()
{
    ProxySettings settings;
    PyDict* result = TRY_OR(return None, settings.all ? newDict() : nullptr);
    result->set(ID(exclude_simple), pyBool(!!settings.number("ExcludeSimpleHostnames").value_or(0)));
    void* list = TRY_OR(return result, settings.get("ExceptionsList"));
    PyTuple* exceptions = newTuple(settings.call<long>("CFArrayGetCount", list));
    for (long i = 0; i < exceptions->size(); ++i)
        exceptions->set(i, TRY(settings.toStr(settings.call<void*>("CFArrayGetValueAtIndex", list, i))));
    return result->set(ID(exceptions), exceptions), result;
}
DEF(scproxy, _get_proxies, "()")()
{
    ProxySettings settings;
    PyDict* result = newDict();
    for (auto [scheme, name] : { std::pair<const char*, std::string> { "http", "HTTP" }, { "https", "HTTPS" }, { "ftp", "FTP" }, { "gopher", "Gopher" }, { "socks", "SOCKS" } }) {
        void* host = TRY_OR(continue, settings.all && settings.number(name + "Enable").value_or(0) ? settings.get(name + "Proxy") : nullptr);
        result->set(newStr(scheme), format(settings.number(name + "Port") ? "http://%S:%d" : "http://%S", TRY(settings.toStr(host)), settings.number(name + "Port").value_or(0)));
    }
    return result;
}
#endif

#include "PySystemModules.inc"

} // namespace JSC::Py
