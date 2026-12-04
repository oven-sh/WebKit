#include "config.h"
#include "PyRemoteDebugging.h"

#include "BaselineJITCode.h"
#include "DFGJITCode.h"
#include "FTLJITCode.h"
#include "InlineCallFrame.h"
#include "JSCBytecodeCacheVersion.h"
#include "LLIntData.h"
#include "LLIntPCRanges.h"
#include "MachineContext.h"
#include "MaxFrameExtentForSlowPathCall.h"
#include "PCToCodeOriginMap.h"
#include "PyCAPI.h"
#include "PyStaticCode.h"
#include "VMEntryRecord.h"
#include <sys/mman.h>
#include <wtf/InlineASM.h>

#if OS(LINUX)
#include <dirent.h>
#include <fcntl.h>
#include <link.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#elif OS(DARWIN)
#include <libproc.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

namespace JSC::Py {

struct Range {
    bool contains(uintptr_t address) const { return address - start < end - start; }
    uintptr_t start { 0 }, end { 0 };
};

// What another process finds first.
struct Directory {
    static constexpr uint64_t ownCookie = 0x3143534a6e497950;
    uint64_t cookie { ownCookie };
    uint32_t version { 0x030f02f0 };
    bool isEnabled { false }, hasScript { false };
    char script[512] { };
    void* pendingWork { nullptr };
    void* stackLimit { nullptr };
    std::array<size_t, 4> engine { }; // The rest is for the same one.
    const Vector<Runtime*>* interpreters { nullptr };
    Range interpreter[2], jit;
    uintptr_t returnPCOfCheckpoints { 0 }, structures { 0 }, *handlers { nullptr };
    const ClassInfo *task { nullptr }, *awaitable { nullptr };
};
extern "C" Directory pythonDirectory WTF_INTERNAL;
#if OS(DARWIN)
__attribute__((section("__DATA,PyInJSC")))
#elif OS(LINUX)
asm(".pushsection .note.python,\"aR\",%note\n.p2align 2\n.long 8, 8, 1\n.asciz \"PyInJSC\"\n.quad pythonDirectory - .\n.popsection\n");
#endif
constinit Directory pythonDirectory REFERENCED_FROM_ASM;

void publishInterpreters(const Vector<Runtime*>& interpreters)
{
    auto& directory = pythonDirectory;
    Runtime* main = interpreters.isEmpty() ? nullptr : mainRuntime;
    directory.interpreter[0] = { untagCodePtr<uintptr_t, CFunctionPtrTag>(LLInt::llintPCRangeStart), untagCodePtr<uintptr_t, CFunctionPtrTag>(LLInt::llintPCRangeEnd) };
    directory.interpreter[1] = { g_opcodeConfig.bytecodePCRangeStart, g_opcodeConfig.bytecodePCRangeEnd };
#if ENABLE(JIT)
    directory.jit = { startOfFixedExecutableMemoryPool<uintptr_t>(), endOfFixedExecutableMemoryPool<uintptr_t>() };
#endif
    directory.returnPCOfCheckpoints = std::bit_cast<uintptr_t>(returnPCOfCheckpoints()), directory.structures = structureIDBase(), directory.handlers = std::bit_cast<uintptr_t*>(LLInt::opcodeMap());
    directory.task = classOfTasks(), directory.awaitable = classOfAwaitables(), directory.interpreters = &interpreters;
    directory.engine = { computeJSCBytecodeCacheVersion(), sizeof(VM), sizeof(Runtime), sizeof(CodeBlock) };
    directory.isEnabled = main && main->config.remoteDebug;
    directory.pendingWork = main ? &main->hasPendingWork : nullptr, directory.stackLimit = main ? &main->vm.pythonStackLimit : nullptr;
    if (main)
        interpreters.last()->vm.setShouldBuildPCToCodeOriginMapping();
}

void runScriptOfDebugger()
{
    TRY_VOID(WTF::atomicLoad(&pythonDirectory.hasScript) && rt().config.remoteDebug && currentRuntime == mainRuntime && isMainThread());
    pythonDirectory.hasScript = false;
    JSString* path = fsDecode({ pythonDirectory.script, strnlen(pythonDirectory.script, sizeof(Directory::script) - 1) });
    TRY_VOID(path->length());
    TRY_OR(return reportUnraisable("Audit hook failed for remote debugger script %U", path), AUDIT("cpython.remote_debugger_script", path));
    JSValue file = TRY_OR(return reportUnraisable("Can't open debugger script %U", path), callIn(ID(_io), ID(open_code), path)), source = callMethod(file, ID(read));
    if (!source)
        reportUnraisable("Error reading debugger script %U", path);
    if (!SUCCEEDS(callMethod(file, ID(close))))
        reportUnraisable("Error closing debugger script %U", path);
    JSValue code = !isBytes(TRY_VOID(source)) ? typeError("expected bytes, %.200s found", source) : compileSource(asBytesObject(source)->chars(), STR("<string>"), 'x', 0);
    if (PyDict* globals = newDict(); !code || !AUDIT("exec", code) || !globals->set(ID(__builtins__), rt().builtins) || !evalCode(as<PyCode>(code), globals, globals))
        reportUnraisable("Error executing debugger script %U", path);
}

// Processes

struct Registers {
    uintptr_t pc, fp, sp, returnAddress, bytecodeOffset, bytecode;
};
[[maybe_unused]] static Registers unpack([[maybe_unused]] PlatformRegisters& all)
{
#if OS(DARWIN) && CPU(X86_64)
    return { all.__rip, all.__rbp, all.__rsp, 0, all.__r8, all.__r13 };
#elif OS(DARWIN)
    return { all.__pc, all.__fp, all.__sp, all.__lr, all.__x[LLInt::LLIntPC], all.__x[LLInt::Registers::pbGPR] };
#elif OS(LINUX) && CPU(X86_64)
    auto* words = reinterpret_cast<uintptr_t*>(all.machineContext.gregs);
    return { words[REG_RIP], words[REG_RBP], words[REG_RSP], 0, words[REG_R8], words[REG_R13] };
#elif OS(LINUX)
    return { all.machineContext.pc, all.machineContext.regs[29], all.machineContext.sp, all.machineContext.regs[30], all.machineContext.regs[LLInt::LLIntPC], all.machineContext.regs[LLInt::Registers::pbGPR] };
#else
    return { };
#endif
}
static bool isFatal() { return errorMatches(ty().PermissionError) || errorMatches(ty().MemoryError) || errorMatches(ty().ProcessLookupError) || !errorMatches(ty().Exception); }
static Failure explain(PyType* type, const char* text, const auto&... arguments) { return isFatal() ? Failure() : raiseFromCause(type, text, arguments...); }

struct Target : Process {
    ~Target();
    bool open(int);
    bool findDirectory();
    size_t readPages(std::span<const uintptr_t>, unsigned first); // How many.
    bool write(void* address, Bytes);
    Failure raiseReadError();
    char stateOf(uint64_t thread);
    void stop(uint64_t thread);
    bool stopAll();
    void resumeAll();
    std::optional<Registers> registersOf(uint64_t thread);

    bool check() { return !error || (error == corrupted ? runtimeError("Inconsistent state at 0x%lx (corrupted remote memory)", unreadable) : raiseReadError()); }
    // Reads again what was needed last time.
    void forget()
    {
        Vector<uintptr_t, 64> used;
        for (auto& [page, entry] : pages)
            entry.second && used.size() < 64 ? used.append(page) : void();
        pages.clear(), error = 0;
        TRY_VOID(!used.isEmpty());
        size_t count = readPages(used, 0);
        for (unsigned i = 0; i < count; ++i)
            pages.try_emplace(used[i], i, false);
        ++batchCount, goodBatchCount += count == used.size(), requestedPageCount += used.size(), deliveredPageCount += count, error = 0;
    }
    // A thread of this process may be stopped in the allocator, so it goes on as soon as its stack is copied.
    std::optional<Registers> copyStackOf(VM& vm)
    {
        RefPtr thread = TRY(vm.apiLock().ownerThread().value_or(nullptr));
        Vector<uintptr_t, 64> wanted { roundDownToMultipleOf(pageSize, std::bit_cast<uintptr_t>(&vm.topEntryFrame)) };
        wanted.appendIfNotContains(roundDownToMultipleOf(pageSize, std::bit_cast<uintptr_t>(&vm.topCallFrame)));
        pages.clear(), contents.grow(std::max(contents.size(), wanted.capacity()));
        PlatformRegisters registers;
        ThreadSuspendLocker locker;
        TRY(thread != Thread::currentMayBeNull() && thread->suspend(locker));
        thread->getRegisters(locker, registers);
        for (uintptr_t page = roundDownToMultipleOf(pageSize, unpack(registers).sp); wanted.size() < wanted.capacity(); page += pageSize)
            wanted.append(page);
        size_t count = readPages(wanted, 0);
        thread->resume(locker);
        for (unsigned i = error = 0; i < count; ++i)
            pages.try_emplace(wanted[i], i, false);
        return unpack(registers);
    }
    bool attach(int process, bool explains, const char* verb, bool looksInside)
    {
        auto fail = [&](const char* text) { return explains && explain(ty().RuntimeError, text); };
        TRY((open(process) || fail("Failed to initialize process handle")) && (findDirectory() || fail("Failed to get Python runtime address")));
        uint32_t version = (*this)(remote->version), own = pythonDirectory.version;
        TRY(check() || fail("Failed to read debug offsets"));
        if (version >> 16 != own >> 16)
            return runtimeError("Can't %s from a Python %d.%d process to a Python %d.%d process", verb, own >> 24, own >> 16 & 0xff, version >> 24, version >> 16 & 0xff) || fail("Invalid debug offsets found");
        auto engine = (*this)(remote->engine);
        return !looksInside || !engine[1] || engine == pythonDirectory.engine || runtimeError("Can't %s to a process running a different build of Python", verb) || fail("Invalid debug offsets found");
    }
    Copies<Runtime*> interpreters() { return items(*TRY((*this)(remote->interpreters))); }

    Directory* remote { nullptr };
    Range text;
    Vector<std::pair<uint64_t, int>> stopped, visibleIDs;
    uint64_t batchCount { 0 }, goodBatchCount { 0 }, requestedPageCount { 0 }, deliveredPageCount { 0 };
};

void Process::copy(const void* from, std::span<uint8_t> to)
{
    for (auto address = std::bit_cast<uintptr_t>(from); !to.empty();) {
        uintptr_t offset = address % pageSize, page = address - offset;
        auto found = pages.find(page);
        if (found == pages.end()) {
            unreadable = error ? unreadable : address;
            if (!isPlausible(page && !(page >> 56)) || !static_cast<Target*>(this)->readPages({ &page, 1 }, pages.size()))
                return zeroSpan(to);
            found = pages.try_emplace(page, pages.size(), true).first;
        }
        found->second.second = true;
        auto part = consumeSpan(to, std::min(to.size(), pageSize - offset));
        memcpySpan(part, std::span(contents[found->second.first]).subspan(offset, part.size())), address += part.size();
    }
}

#if OS(LINUX)

const bool supportsRemoteDebugging = true;
static std::string pathOf(int pid, const char* name, uint64_t thread = 0) { return "/proc/" + std::to_string(pid) + (thread ? "/task/" + std::to_string(thread) : "") + name; }
static std::string contentsOf(const std::string& path)
{
    std::string result(4 * KB, 0);
    int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    result.resize(file < 0 ? 0 : std::max<ssize>(::read(file, result.data(), result.size()), 0));
    return file < 0 || close(file), result;
}
static std::optional<Vector<int>> numbersIn(const std::string& path)
{
    Vector<int> result;
    DIR* directory = TRY(opendir(path.c_str()));
    while (dirent* entry = readdir(directory))
        atoi(entry->d_name) > 0 ? result.append(atoi(entry->d_name)) : void();
    return closedir(directory), result;
}
static std::pair<char, int> stateAndParent(int pid, uint64_t thread = 0)
{
    std::pair<char, int> result { 0, -1 };
    if (auto text = contentsOf(pathOf(pid, "/stat", thread)); text.contains(')'))
        sscanf(text.c_str() + text.rfind(')'), ") %c %d", &result.first, &result.second);
    return result;
}
static std::optional<Vector<std::pair<int, int>>> processesAndParents() { return TRY_OR(return osError(STR("/proc")), numbersIn("/proc")).map([](int pid) { return std::pair { pid, stateAndParent(pid).second }; }); }

Target::~Target() { resumeAll(), handle && close(handle - 1); }
bool Target::open(int process) { return pid = process, true; }
static bool openMemory(Target& target) { return target.pid == getpid() ? errno != EFAULT && (target.handle = ::open("/proc/self/mem", O_RDWR | O_CLOEXEC) + 1) : errno == ENOSYS && (target.handle = ::open(pathOf(target.pid, "/mem").c_str(), O_RDWR | O_CLOEXEC) + 1); }
size_t Target::readPages(std::span<const uintptr_t> addresses, unsigned first)
{
    contents.grow(std::max(contents.size(), first + addresses.size()));
    iovec local { &contents[first], addresses.size() * pageSize };
    Vector<iovec, 64> ranges(addresses.size(), [&](size_t i) { return iovec { std::bit_cast<void*>(addresses[i]), pageSize }; });
    ssize count = handle ? -1 : process_vm_readv(pid, &local, 1, ranges.span().data(), ranges.size(), 0);
    if (count < 0 && (handle || openMemory(*this)))
        count = pread(handle - 1, local.iov_base, pageSize, addresses[0]);
    error = error ?: count < 0 ? errno : !count * ESRCH;
    return ++readCount, byteCount += count = std::max<ssize>(count, 0), count / pageSize;
}
Failure Target::raiseReadError() { return errno = error, osError(), explain(ty().OSError, "%s failed for PID %d at address 0x%lx (size %zu, partial read 0 bytes): %s", handle ? "preadv" : "process_vm_readv", pid, unreadable, pageSize, strerror(error)); }
bool Target::write(void* address, Bytes bytes)
{
    iovec local { const_cast<uint8_t*>(bytes.data()), bytes.size() }, range { address, bytes.size() };
    return (!handle && process_vm_writev(pid, &local, 1, &range, 1, 0) >= 0) || ((handle || openMemory(*this)) && pwrite(handle - 1, bytes.data(), bytes.size(), std::bit_cast<off_t>(address)) >= 0) || osError();
}
bool Target::findDirectory()
{
    uintptr_t headers = 0, count = 0, bias = 0;
    auto path = pathOf(pid, "/auxv"), vector = (errno = 0, contentsOf(path));
    if (int reason = errno)
        osError(newStr(path)), explain(ty().OSError, "Cannot open process memory map file '%s' for PID %d section search: %s", path.c_str(), pid, strerror(reason));
    for (auto& entry : spanReinterpretCast<const Elf64_auxv_t>(bytesOf(vector).first(vector.size() & ~15)))
        headers = entry.a_type == AT_PHDR ? entry.a_un.a_val : headers, count = entry.a_type == AT_PHNUM ? entry.a_un.a_val : count;
    for (auto& header : items(std::bit_cast<Elf64_Phdr*>(headers), count)) {
        uintptr_t start = header.p_vaddr + (bias = header.p_type == PT_PHDR ? headers - header.p_vaddr : bias), end = start + header.p_memsz, mask = header.p_align - 1;
        text = header.p_type == PT_LOAD && (header.p_flags & PF_X) && !text.end ? Range { start, end } : text;
        while (header.p_type == PT_NOTE && start < end && !error) {
            auto note = read<Elf64_Nhdr>(std::bit_cast<void*>(start));
            auto name = read<std::array<char, 8>>(std::bit_cast<void*>(start + sizeof(note)));
            if (start = (start + sizeof(note) + note.n_namesz + mask) & ~mask; !memcmp(name.data(), "PyInJSC", 8))
                remote = std::bit_cast<Directory*>(start + read<uintptr_t>(std::bit_cast<void*>(start)));
            start = (start + note.n_descsz + mask) & ~mask;
        }
    }
    if (remote && (*this)(remote->cookie) == Directory::ownCookie)
        return true;
    TRY((!hasError() && check()) || !errorMatches(ty().PermissionError));
    PyException* cause = takeError();
    return runtimeError("Failed to find the PyRuntime section in process %d on Linux platform", pid), chainError(cause);
}

// The process may number its threads differently.
static uint64_t visibleID(Target& target, uint64_t thread)
{
    auto find = [&] { return std::ranges::find(target.visibleIDs, thread, &std::pair<uint64_t, int>::first); };
    if (find() == target.visibleIDs.end()) {
        target.visibleIDs = numbersIn(pathOf(target.pid, "/task")).value_or(Vector<int> { }).map([&](int id) {
            auto status = contentsOf(pathOf(target.pid, "/status", id));
            return std::pair<uint64_t, int>(status.contains("\nNSpid:") ? atoi(status.c_str() + status.rfind('\t', status.find('\n', status.find("\nNSpid:") + 1))) : id, id);
        });
    }
    return find() == target.visibleIDs.end() ? 0 : find()->second;
}
char Target::stateOf(uint64_t thread) { return stateAndParent(pid, TRY(visibleID(*this, thread))).first; }

static std::atomic<int> lastInspected[8];
bool isStopForInspection(int pid, int status) { return lastInspected[pid % 8] == pid && (status >> 8 == PTRACE_EVENT_STOP || (status != SIGSTOP && status != SIGTSTP && status != SIGTTIN && status != SIGTTOU)); }
// Another thread may be waiting for the process, and be the one that is told.
static void seize(Target& target, int id)
{
    TRY_VOID(!ptrace(PTRACE_SEIZE, id, 0, 0));
    lastInspected[id % 8] = id;
    ptrace(PTRACE_INTERRUPT, id, 0, 0);
    siginfo_t info { };
    for (unsigned i = 1; ptrace(PTRACE_GETSIGINFO, id, 0, &info) && errno == ESRCH && (i % 64 || !strchr("ZX", stateAndParent(target.pid, id).first)); ++i)
        sched_yield();
    target.stopped.append({ id, info.si_code >> 8 == PTRACE_EVENT_STOP ? 0 : info.si_signo });
}
void Target::stop(uint64_t thread) { strchr("D", stateOf(thread)) ? void() : seize(*this, visibleID(*this, thread)); }
bool Target::stopAll()
{
    for (int id : TRY_OR(return errno == ENOENT || errno == ESRCH ? raise(ty().ProcessLookupError, "Process %d has terminated", pid) : osError(newStr(pathOf(pid, "/task"))), numbersIn(pathOf(pid, "/task"))))
        seize(*this, id);
    return true;
}
void Target::resumeAll()
{
    std::ranges::partition(stopped, [&](auto& thread) { return static_cast<int>(thread.first) != pid; });
    for (auto [id, signal] : stopped) {
        if (ptrace(PTRACE_DETACH, id, 0, signal) && (static_cast<int>(id) != pid || stateAndParent(pid).second != getpid()) && strchr("ZXR", stateAndParent(pid, id).first))
            waitpid(id, nullptr, __WALL);
    }
    stopped.shrink(0);
}
std::optional<Registers> Target::registersOf(uint64_t thread)
{
    user_regs_struct registers;
    iovec range { &registers, sizeof(registers) };
    TRY(!ptrace(PTRACE_GETREGSET, visibleID(*this, thread), NT_PRSTATUS, &range));
#if CPU(X86_64)
    return Registers { registers.rip, registers.rbp, registers.rsp, 0, registers.r8, registers.r13 };
#else
    return Registers { registers.pc, registers.regs[29], registers.sp, registers.regs[30], registers.regs[LLInt::LLIntPC], registers.regs[LLInt::Registers::pbGPR] };
#endif
}

#elif OS(DARWIN)

const bool supportsRemoteDebugging = true;
bool isStopForInspection(int, int) { return false; }
static std::optional<Vector<std::pair<int, int>>> processesAndParents()
{
    Vector<int> pids(std::max(proc_listallpids(nullptr, 0), 0) + 64);
    int count = proc_listallpids(pids.mutableSpan().data(), pids.sizeInBytes());
    TRY(count > 0 || raise(ty().OSError, "Failed to list PIDs"));
    return WTF::map(pids.span().first(count), [](int pid) {
        proc_bsdinfo info;
        return std::pair<int, int>(pid, proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info) ? info.pbi_ppid : -1);
    });
}
static void forgetThreads(Target& target)
{
    for (auto [thread, port] : std::exchange(target.visibleIDs, { }))
        mach_port_deallocate(mach_task_self(), port);
}
Target::~Target() { resumeAll(), forgetThreads(*this), handle && mach_port_deallocate(mach_task_self(), handle); }
bool Target::open(int process)
{
    mach_port_t task = 0;
    kern_return_t result = task_for_pid(mach_task_self(), pid = process, &task);
    return handle = task, !result || raise(ty().PermissionError, "Cannot get task port for PID %d (kern_return_t: %d). This typically requires running as root or having the 'com.apple.system-task-ports' entitlement.", pid, result);
}
size_t Target::readPages(std::span<const uintptr_t> addresses, unsigned first)
{
    contents.grow(std::max(contents.size(), first + addresses.size()));
    for (size_t i = 0; i < addresses.size(); ++i, ++readCount, byteCount += pageSize) {
        if (mach_vm_size_t size; kern_return_t result = mach_vm_read_overwrite(handle, addresses[i], pageSize, std::bit_cast<mach_vm_address_t>(&contents[first + i]), &size))
            return error = error ?: result, i;
    }
    return addresses.size();
}
Failure Target::raiseReadError()
{
    if (int process; pid_for_task(handle, &process) || error == KERN_NO_SPACE || error == KERN_MEMORY_ERROR)
        return raise(ty().ProcessLookupError, "Process %d is no longer accessible (process terminated)", pid);
    if (error == KERN_PROTECTION_FAILURE)
        return raise(ty().PermissionError, "Memory protection failure reading from PID %d at address 0x%lx (size %zu): insufficient permissions", pid, unreadable, pageSize);
    return runtimeError("mach_vm_read_overwrite failed for PID %d at address 0x%lx (size %zu): kern_return_t %d", pid, unreadable, pageSize, error);
}
bool Target::write(void* address, Bytes bytes)
{
    kern_return_t result = mach_vm_write(handle, std::bit_cast<mach_vm_address_t>(address), std::bit_cast<vm_offset_t>(bytes.data()), bytes.size());
    return !result || (result == KERN_PROTECTION_FAILURE ? raise(ty().PermissionError, "Not enough permissions to write memory") : runtimeError("Unknown error writing memory: %d", result));
}
bool Target::findDirectory()
{
    task_dyld_info_data_t info { };
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    task_info(handle, TASK_DYLD_INFO, reinterpret_cast<task_info_t>(&info), &count);
    auto* header = std::bit_cast<mach_header_64*>((*this)((*this)(std::bit_cast<dyld_all_image_infos*>(info.all_image_info_addr)->infoArray)->imageLoadAddress));
    auto* command = reinterpret_cast<char*>(header + 1);
    for (uintptr_t left = (*this)(header->ncmds), slide = 0; left-- && !error; command += read<load_command>(command).cmdsize) {
        auto segment = read<segment_command_64>(command);
        if (segment.cmd == LC_SEGMENT_64 && !strncmp(segment.segname, SEG_TEXT, 16))
            slide = std::bit_cast<uintptr_t>(header) - segment.vmaddr, text = { segment.vmaddr + slide, segment.vmaddr + slide + segment.vmsize };
        for (auto& section : items(reinterpret_cast<section_64*>(command + sizeof(segment)), (segment.cmd == LC_SEGMENT_64) * segment.nsects))
            remote = strncmp(section.sectname, "PyInJSC", 16) ? remote : std::bit_cast<Directory*>(section.addr + slide);
    }
    return (remote && (*this)(remote->cookie) == Directory::ownCookie) || runtimeError("Failed to find the PyRuntime section in process %d on macOS platform", pid);
}
static thread_act_t portOf(Target& target, uint64_t thread)
{
    auto find = [&] { return std::ranges::find(target.visibleIDs, thread, &std::pair<uint64_t, int>::first); };
    thread_act_array_t ports;
    if (mach_msg_type_number_t count; find() == target.visibleIDs.end() && !task_threads(target.handle, &ports, &count)) {
        auto found = WTF::map(std::span(ports, count), [](thread_act_t port) {
            thread_identifier_info_data_t info { };
            mach_msg_type_number_t size = THREAD_IDENTIFIER_INFO_COUNT;
            return thread_info(port, THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&info), &size), std::pair<uint64_t, int>(info.thread_id, port);
        });
        forgetThreads(target), target.visibleIDs = WTF::move(found);
        vm_deallocate(mach_task_self(), std::bit_cast<vm_address_t>(ports), count * sizeof(*ports));
    }
    return find() == target.visibleIDs.end() ? 0 : find()->second;
}
char Target::stateOf(uint64_t thread)
{
    thread_basic_info_data_t info;
    mach_msg_type_number_t size = THREAD_BASIC_INFO_COUNT;
    return thread_info(portOf(*this, thread), THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &size) ? 0 : info.run_state == TH_STATE_RUNNING ? 'R' : 'S';
}
// The task goes on when the token is lost with this process.
bool Target::stopAll()
{
    task_suspension_token_t token;
    kern_return_t result = task_suspend2(handle, &token);
    return result ? raise(result == MACH_SEND_INVALID_DEST ? ty().ProcessLookupError : ty().RuntimeError, result == MACH_SEND_INVALID_DEST ? "Process %d has terminated" : "task_suspend failed for PID %d: kern_return_t %d", pid, result) : (stopped.append({ 0, token }), true);
}
void Target::stop(uint64_t) { stopped.isEmpty() && pid != getpid() && !stopAll() ? clearError() : void(); }
void Target::resumeAll() { stopped.isEmpty() || task_resume2(stopped.takeLast().second); }
std::optional<Registers> Target::registersOf(uint64_t thread)
{
    PlatformRegisters registers;
    mach_msg_type_number_t size = sizeof(registers) / sizeof(natural_t);
#if CPU(X86_64)
    constexpr thread_state_flavor_t flavor = x86_THREAD_STATE64;
#else
    constexpr thread_state_flavor_t flavor = ARM_THREAD_STATE64;
#endif
    TRY(!stopped.isEmpty() && !thread_get_state(portOf(*this, thread), flavor, reinterpret_cast<thread_state_t>(&registers), &size));
    return unpack(registers);
}

#else

const bool supportsRemoteDebugging = false;
bool isStopForInspection(int, int) { return false; }
static std::optional<Vector<std::pair<int, int>>> processesAndParents() { return raise(ty().NotImplementedError, "Subprocess enumeration not supported on this platform"); }
Target::~Target() = default;
bool Target::open(int) { return true; }
bool Target::findDirectory() { return runtimeError("Reading the PyRuntime section is not supported on this platform"); }
size_t Target::readPages(std::span<const uintptr_t>, unsigned) { RELEASE_ASSERT_NOT_REACHED(); }
bool Target::write(void*, Bytes) { RELEASE_ASSERT_NOT_REACHED(); }
Failure Target::raiseReadError() { RELEASE_ASSERT_NOT_REACHED(); }
char Target::stateOf(uint64_t) { RELEASE_ASSERT_NOT_REACHED(); }
void Target::stop(uint64_t) { RELEASE_ASSERT_NOT_REACHED(); }
bool Target::stopAll() { return raise(ty().NotImplementedError, "pause_threads is not supported on this platform"); }
void Target::resumeAll() { }
std::optional<Registers> Target::registersOf(uint64_t) { RELEASE_ASSERT_NOT_REACHED(); }

#endif

bool executeRemotely(int pid, JSValue script)
{
    PyBytes* path = TRY(fsConvert(script));
    TRY(AUDIT("sys.remote_exec", pyInt(pid), script));
    if (access(path->chars(), F_OK | R_OK))
        return errno == ENOENT ? raise(ty().FileNotFoundError, "Script file does not exist") : errno == EACCES ? raise(ty().PermissionError, "Script file cannot be read") : osError();
    TRY(supportsRemoteDebugging ? rt().config.remoteDebug || runtimeError("Remote debugging is not enabled") : runtimeError("Remote debugging is not supported on this platform"));
    Target target;
    TRY(target.attach(pid, false, "send commands", false));
    auto directory = target(*target.remote);
    TRY(target.check() && (directory.stackLimit || runtimeError("Can't find a running interpreter in the remote process")));
    TRY((directory.isEnabled || runtimeError("Remote debugging is not enabled in the remote process")) && (path->span().size() < sizeof(directory.script) || valueError("Debugger script path is too long")));
    return target.write(target.remote->script, { path->data(), path->span().size() + 1 }) && target.write(&target.remote->hasScript, asByteSpan(true))
        && target.write(directory.pendingWork, asByteSpan<uint8_t>(UINT8_MAX)) && target.write(directory.stackLimit, asByteSpan(UINTPTR_MAX));
}

PY_STRUCT(TaskInfo, "_remote_debugging.TaskInfo", task_id, task_name, coroutine_stack, awaited_by)
PY_STRUCT(LocationInfo, "_remote_debugging.LocationInfo", lineno, end_lineno, col_offset, end_col_offset)
PY_STRUCT(RemoteFrameInfo, "_remote_debugging.FrameInfo", filename, location, funcname, opcode)
PY_STRUCT(CoroInfo, "_remote_debugging.CoroInfo", call_stack, task_name)
PY_STRUCT(ThreadInfo, "_remote_debugging.ThreadInfo", thread_id, status, frame_info)
PY_STRUCT(InterpreterInfo, "_remote_debugging.InterpreterInfo", interpreter_id, threads)
PY_STRUCT(AwaitedInfo, "_remote_debugging.AwaitedInfo", thread_id, awaited_by)
PY_STRUCT(GCStatsInfo, "_remote_debugging.GCStatsInfo", gen, iid, ts_start, ts_stop, collections, collected, uncollectable, candidates, heap_size, duration)

static std::optional<uint64_t> takeVarint(Bytes& bytes, uint64_t limit = UINT32_MAX)
{
    uint64_t result = 0;
    for (size_t i = 0; i < bytes.size() && i < 10; ++i) {
        if (result |= static_cast<uint64_t>(bytes[i] & 0x7f) << 7 * i; !(bytes[i] & 0x80))
            return result <= limit ? (skip(bytes, i + 1), std::optional(result)) : std::nullopt;
    }
    return { };
}
static int32_t withSign(uint32_t value) { return value >> 1 ^ -(value & 1); }
static PyDict* dictOfPairs(std::initializer_list<std::pair<const char*, JSValue>> pairs)
{
    PyDict* result = newDict();
    for (auto [name, value] : pairs)
        result->set(intern(newStr(name)), value);
    return result;
}
static JSValue percentage(uint64_t part, uint64_t whole) { return pyFloat(whole ? 100.0 * part / whole : 0); }

// Stacks

enum ThreadStatus { HasLock = 1, IsOnCPU = 2, IsUnknown = 4, WantsLock = 8, HasException = 16, IsMain = 32 };
enum Mode { Wall, CPU, GIL, All, Exceptions };
constexpr unsigned maxDepth = 1024 + 512;

struct Inspector {
    template<typename T> T* dataOf(const FixedVector<T>& vector) { return std::bit_cast<T*>(process.read<uintptr_t>(&vector) + FixedVector<T>::Storage::offsetOfData()); }
    Copies<uint8_t> contentsOf(PyBytes* bytes) { return process.items(bytes->data(), process(bytes->byteCount)); }
    uintptr_t peek(uintptr_t address) { return SetForScope(process.error, 0), process.read<uintptr_t>(std::bit_cast<void*>(address)); }
    uintptr_t returnAddressAt(uintptr_t address) { return peek(address) & JSRopeString::CompactFibers::addressMask; }
    bool inherits(JSValue value, const ClassInfo* info)
    {
        uintptr_t structure = directory.structures + process.read<StructureID>(TRY(process.typeOf(value) >= ObjectType ? value.asCell() : nullptr)).decontaminate().bits();
        return peek(structure + Structure::classInfoOffset()) == std::bit_cast<uintptr_t>(info);
    }

    Copies<char16_t> charactersOf(JSValue value, size_t limit)
    {
        Copies<char16_t> result;
        Copies<JSString*, 4> pending { static_cast<JSString*>((process.typeOf(value) >= ObjectType ? value = process(static_cast<PyBox*>(value.asCell())->value) : value).asCell()) };
        for (process.isPlausible(process.typeOf(value) == StringType); !process.error && !pending.isEmpty() && result.size() < 2 * limit && process.isPlausible(pending.size() < MB);) {
            alignas(JSRopeString) auto bytes = process.read<std::array<uint8_t, sizeof(JSRopeString)>>(pending.last());
            auto& rope = reinterpret_cast<JSRopeString&>(bytes);
            JSString* base = rope.isRope() && rope.isSubstring() ? rope.substringBase() : pending.last();
            if (pending.removeLast(); rope.isRope() && !rope.isSubstring()) {
                for (unsigned i = JSRopeString::s_maxInternalRopeLength; i--;)
                    rope.fiber(i) ? pending.append(rope.fiber(i)) : void();
                continue;
            }
            alignas(StringImpl) auto header = process.read<std::array<uint8_t, sizeof(StringImpl)>>(process.read<void*>(std::bit_cast<char*>(base) + JSString::offsetOfValue()));
            auto& impl = reinterpret_cast<StringImpl&>(header);
            size_t start = rope.isRope() ? rope.substringOffset() : 0, length = std::min<size_t>(rope.isRope() ? rope.length() : impl.length(), 2 * limit);
            impl.is8Bit() ? result.append(process.items(impl.span8().data() + start, length).span()) : result.append(process.items(impl.span16().data() + start, length).span());
        }
        return result;
    }
    auto positionOf(PyCode* code, int lasti)
    {
        auto [entry, isNew] = lineTables.try_emplace(code);
        return PyCode::Ranges(isNew ? entry->second = contentsOf(process(code->lineTable)) : entry->second, process(code->firstLine)).at(lasti);
    }

    struct Origin {
        InlineCallFrame* inlined;
        unsigned offset;
    };
    Origin decode(const CodeOrigin& remote)
    {
        alignas(CodeOrigin) auto bytes = process.read<std::array<uint8_t, sizeof(CodeOrigin)>>(&remote);
        auto& origin = reinterpret_cast<CodeOrigin&>(bytes);
        return origin.isOutOfLine() ? Origin { process(origin.outOfLineCodeOrigin()->inlineCallFrame), process(origin.outOfLineCodeOrigin()->bytecodeIndex).offset() } : Origin { origin.inlineCallFrame(), origin.bytecodeIndex().offset() };
    }
    struct Block {
        bool isPython { false };
        DFG::CommonData* optimized { nullptr };
    };
    static CodeBlock* const& codeBlockOf(uintptr_t frame) { return std::bit_cast<CodeBlock**>(frame)[static_cast<int>(CallFrameSlot::codeBlock)]; }
    Block blockAt(uintptr_t frame)
    {
        SetForScope mayBeAnything(process.error, 0);
        CodeBlock* block = TRY(process.read<CalleeBits>(&codeBlockOf(frame) + 1).isNativeCallee() ? nullptr : process(codeBlockOf(frame)));
        if (auto found = blocks.find(block); found != blocks.end())
            return found->second;
        TRY(process.read<StructureID>(block) && process.typeOf(block) == CodeBlockType && process(block->m_vm) == vm && process(block->m_jitCode));
        JITCode* code = process(block->m_jitCode);
        auto type = process.read<JITType>(std::bit_cast<char*>(code) + JITCode::offsetOfJITType());
        return blocks[block] = { !!process(process(block->m_unlinkedCode)->m_pythonArgumentCountIncludingThis), type == JITType::DFGJIT ? &static_cast<DFG::JITCode*>(code)->common : type == JITType::FTLJIT ? &static_cast<FTL::JITCode*>(code)->common : nullptr };
    }
    Origin callSiteOf(uintptr_t frame)
    {
        unsigned bits = peek(frame + static_cast<int>(CallFrameSlot::argumentCountIncludingThis) * sizeof(Register)) >> 32;
        auto* common = TRY_OR(return (Origin { nullptr, bits }), blockAt(frame).optimized);
        auto [entry, isNew] = callSites.try_emplace({ common, bits });
        if (auto all = isNew ? process.spanOf(process(common->codeOrigins)->m_codeOrigins) : std::span<const CodeOrigin>(); isNew && process.isPlausible(bits < all.size()))
            entry->second = decode(all[bits]);
        return entry->second;
    }

    // The functions that run in one frame of the machine, innermost first.
    struct Level {
        PyCode* code;
        int lasti;
        FrameLayout::Place generator;
        JSValue description;
    };
    Copies<Level, 1>& levelsAt(uintptr_t frame, Origin origin)
    {
        auto [entry, isNew] = sites.try_emplace({ origin.inlined ?: static_cast<void*>(process(codeBlockOf(frame))), origin.offset });
        ++(isNew ? framesRead : framesRemembered);
        for (bool goesOn = isNew; goesOn && !process.error; origin = (goesOn = origin.inlined) ? decode(origin.inlined->directCaller) : origin) {
            CodeBlock* block = origin.inlined ? process(origin.inlined->baselineCodeBlock) : process(codeBlockOf(frame));
            auto* constants = dataOf(process(block->m_unlinkedCode)->m_constantRegisters);
            auto* linked = process.read<LinkedCode*>(constants);
            alignas(JSInstructionStream) auto stream = process.read<std::array<uint8_t, sizeof(JSInstructionStream)>>(process(process(block->m_unlinkedCode)->m_instructions));
            int lasti = origin.offset >= reinterpret_cast<JSInstructionStream&>(stream).size() ? -1 : lastiAt(contentsOf(process.read<PyBytes*>(process.read<PyTuple*>(constants + 1)->data() + LinkedCode::Locations)), origin.offset);
            bool resumes = process(linked->executables[static_cast<int>(Form::Resume)]) == process(block->m_ownerExecutable);
            auto* variables = origin.inlined ? &origin.inlined->m_pythonVariables : blockAt(frame).optimized ? &blockAt(frame).optimized->m_pythonVariables : nullptr;
            if (lasti >= (resumes ? 0 : process(process(linked->code)->firstTraceable) * 2) && process.isPlausible(entry->second.size() < maxDepth)) {
                entry->second.append({ process(linked->code), lasti,
                    !resumes ? ValueRecovery::constant({ }) : variables ? process(*dataOf(*variables)) : ValueRecovery::displacedInJSStack(virtualRegisterForArgumentIncludingThis(0), DataFormatJS), { } });
            }
        }
        return entry->second;
    }

    struct MachineCode {
        Range range;
        size_t frameSize { 0 };
        bool onlyKnowsLines { false };
        Copies<std::pair<uintptr_t, Origin>> origins { };
    };
    bool isInterpreter(uintptr_t pc) { return directory.interpreter[0].contains(pc) || directory.interpreter[1].contains(pc); }
    bool isGenerated(uintptr_t pc) { return isInterpreter(pc) || directory.jit.contains(pc) || staticCode.contains(pc) || directory.returnPCOfCheckpoints - pc < 2; }
    // A frame goes on with static code after its function has been compiled again.
    const StaticFunction* staticFunctionAt(uintptr_t pc)
    {
        if (auto* start = std::bit_cast<uint32_t*>(staticCode.start); staticFunctions.isEmpty())
            std::ranges::sort(staticFunctions = process.items(start + 1, process(*start)));
        auto after = std::ranges::upper_bound(staticFunctions, pc - staticCode.start);
        return std::bit_cast<StaticFunction*>(staticCode.start + TRY(after == staticFunctions.begin() ? 0 : after[-1])) - 1;
    }
    const MachineCode& codeOf(uintptr_t frame, uintptr_t pc)
    {
        Block kind = blockAt(frame);
        CodeBlock* block = TRY_OR(return machineCodes[{ }], kind.isPython ? process(codeBlockOf(frame)) : nullptr);
        JITCode* code = process(block->m_jitCode);
        alignas(JITCode) auto bytes = process.read<std::array<uint8_t, sizeof(JITCode)>>(code);
        uintptr_t entryPoint = std::bit_cast<uintptr_t>(reinterpret_cast<JITCode&>(bytes).addressForCall());
        bool runsStaticCode = staticCode.end && !kind.optimized && peek(frame + vmRegister().offsetInBytes()) == std::bit_cast<uintptr_t>(vm);
        auto* function = !runsStaticCode ? nullptr : staticCode.contains(entryPoint) ? std::bit_cast<StaticFunction*>(entryPoint) - 1 : staticCode.contains(pc) ? staticFunctionAt(pc) : nullptr;
        auto [entry, isNew] = machineCodes.try_emplace({ block, function ?: static_cast<const void*>(code) });
        if (auto* extent = isNew && function && process(function->entryCount) ? StaticFunction::extentOf(function, process(function->entryCount)) : nullptr) {
            auto& result = entry->second = { { std::bit_cast<uintptr_t>(function->code()), std::bit_cast<uintptr_t>(function->code() + process(extent->size)) }, process(function->frameSize), true };
            auto table = process.items(std::bit_cast<uint8_t*>(extent) - process(extent->distanceFromLines), process(extent->sizeOfLines));
            result.origins.append({ result.range.start, { } });
            for (Bytes lines = table; auto distance = takeVarint(lines);)
                result.origins.append({ result.origins.last().first + *distance, { nullptr, result.origins.last().second.offset + withSign(takeVarint(lines).value_or(0)) } });
        } else if (auto* map = !isNew ? nullptr : kind.optimized ? process(kind.optimized->m_pcToCodeOriginMap) : reinterpret_cast<JITCode&>(bytes).jitType() == JITType::BaselineJIT ? process(static_cast<BaselineJITCode*>(code)->m_pcToCodeOriginMap) : nullptr) {
            size_t count = kind.optimized ? process(kind.optimized->frameRegisterCount) : roundLocalRegisterCountForFramePointerOffset(process(block->m_numCalleeLocals) + maxFrameExtentForSlowPathCallInRegisters);
            auto& result = entry->second = { { process(map->m_pcRangeStart), process(map->m_pcRangeEnd) + 1 }, count * sizeof(Register) };
            auto addresses = process.items(process(map->m_compressedPCs), process(map->m_compressedPCBufferSize)), origins = process.items(process(map->m_compressedCodeOrigins), process(map->m_compressedCodeOriginsSize));
            auto take = []<typename T>(Bytes& bytes, T) { return bytes.size() < sizeof(T) ? (bytes = { }, T()) : WTF::unalignedLoad<T>(consumeSpan(bytes, sizeof(T)).data()); };
            std::pair<uintptr_t, Origin> last { };
            for (Bytes a = addresses, b = origins; !a.empty(); result.origins.append(last)) {
                last.first += take(a, uint8_t()) ?: take(a, uintptr_t()), last.second.offset += take(b, int8_t()) ?: take(b, intptr_t());
                last.second.inlined = take(b, int8_t()) ? take(b, last.second.inlined) : nullptr;
            }
        }
        return entry->second;
    }
    Origin originAt(uintptr_t frame, uintptr_t pc, bool isCalling)
    {
        auto& code = codeOf(frame, pc);
        auto after = std::ranges::upper_bound(code.origins, pc, { }, &std::pair<uintptr_t, Origin>::first);
        auto isUnknown = [&] { return after - 1 != code.origins.begin() && !after[-1].second.inlined && !after[-1].second.offset; };
        if (!code.range.contains(pc) || after == code.origins.begin() || (isCalling && isUnknown()))
            return callSiteOf(frame);
        while (isUnknown())
            --after;
        auto lineOf = [&](Level& level) { return positionOf(level.code, level.lasti).line; };
        return code.onlyKnowsLines && std::ranges::equal(levelsAt(frame, after[-1].second), levelsAt(frame, callSiteOf(frame)), { }, lineOf, lineOf) ? callSiteOf(frame) : after[-1].second;
    }
    // Where the frame has left its own code, if it does so with this stack.
    uintptr_t departureOf(uintptr_t frame, uintptr_t lowestSlot, uintptr_t highestSlot)
    {
        uintptr_t slot = frame - codeOf(frame, 0).frameSize - sizeof(void*);
        return slot >= lowestSlot && slot <= highestSlot && codeOf(frame, 0).range.contains(returnAddressAt(slot) - 1) ? returnAddressAt(slot) - 1 : 0;
    }
    // Calls do not preserve the register that has the offset.
    Origin originInInterpreter(Registers registers)
    {
        TRY(process.read<uintptr_t>(&process(codeBlockOf(registers.fp))->m_instructionsRawPointer) == registers.bytecode);
        for (unsigned i = 0; uintptr_t handler : process.items(directory.handlers, handlers.empty() * 3 * numOpcodeIDs))
            handlers[handler] = i++ % numOpcodeIDs;
        auto isExecuting = [&](uintptr_t offset) {
            auto after = handlers.upper_bound(registers.pc);
            uint8_t first = peek(registers.bytecode + offset), second = peek(registers.bytecode + offset + 1);
            return after != handlers.begin() && (--after)->second == (first == op_wide16 || first == op_wide32 ? second : first);
        };
        uintptr_t offset = std::min(registers.bytecodeOffset, registers.bytecodeOffset - registers.bytecode);
        return offset >> 32 || (!isExecuting(offset) && isExecuting(callSiteOf(registers.fp).offset)) ? callSiteOf(registers.fp) : Origin { nullptr, static_cast<unsigned>(offset) };
    }
    // Compiled code does not keep track of where it is.
    std::optional<std::pair<uintptr_t, std::optional<Origin>>> topFrame(Registers registers, uintptr_t entryFrame)
    {
        uintptr_t pc = registers.pc, fp = registers.fp, sp = registers.sp, returnAddress = registers.returnAddress;
        auto found = [&](uintptr_t frame, uintptr_t at) { return std::pair { frame, blockAt(frame).isPython ? std::optional(originAt(frame, at, at != registers.pc)) : std::nullopt }; };
        if (constexpr uintptr_t moveStackPointerToFramePointer = 0xe58948; isX86_64())
            returnAddress = sp & 8 ? peek(sp) : (peek(pc) & 0xffffff) == moveStackPointerToFramePointer ? peek(sp + 8) : 0;
        else if (returnAddress &= JSRopeString::CompactFibers::addressMask; returnAddress == returnAddressAt(fp + 8) || isInterpreter(pc) || codeOf(fp, pc).range.contains(pc))
            returnAddress = 0;
        if (isGenerated(returnAddress))
            pc = returnAddress - 1;
        else if (isInterpreter(pc) && fp > sp && fp < entryFrame && blockAt(fp).isPython && !blockAt(fp).optimized)
            return std::pair { fp, originInInterpreter(registers) };
        for (uintptr_t slot = sp; !isGenerated(pc) && !process.text.contains(pc) && slot < sp + 512; slot += sizeof(void*)) {
            for (uintptr_t saved = slot; isGenerated(returnAddressAt(slot)) && saved >= sp && saved > slot - 64; saved -= sizeof(void*)) {
                if (uintptr_t frame = saved == slot ? fp : peek(saved); frame > slot && frame < entryFrame && departureOf(frame, slot, slot))
                    return found(frame, returnAddressAt(slot) - 1);
            }
        }
        for (; fp >= sp && fp < entryFrame && !(fp & 15); sp = fp + 8, fp = peek(fp)) {
            uintptr_t caller = returnAddressAt(fp + 8);
            if (isGenerated(pc) && isGenerated(caller) && fp > sp)
                return found(fp, codeOf(fp, pc).range.contains(pc) ? pc : departureOf(fp, registers.sp, fp));
            TRY(isGenerated(pc = caller - 1) || process.text.contains(pc));
        }
        return std::pair { TRY(fp == entryFrame ? fp : 0), std::nullopt };
    }
    bool mayBeCompiledJavaScript([[maybe_unused]] EntryFrame* entryFrame)
    {
#if ENABLE(AOT)
        return process(vm->m_aotState.hasCompiledCode) && process.typeOf(process(vmEntryRecord(entryFrame)->m_context)) != PyCallableType;
#else
        return false;
#endif
    }
    // Native code has no level. Ends when `visit` returns false.
    void walk(const RemoteThread& thread, const auto& visit)
    {
        EntryFrame* entryFrame = thread.topEntryFrame;
        auto registers = thread.isRunning && entryFrame && !mayBeCompiledJavaScript(entryFrame) ? process.pid == getpid() ? ownRegisters : process.registersOf(thread.nativeID) : std::nullopt;
        auto [frame, origin] = (registers ? topFrame(*registers, std::bit_cast<uintptr_t>(entryFrame)) : std::nullopt).value_or(std::pair { std::bit_cast<uintptr_t>(thread.topCallFrame), std::nullopt });
        for (unsigned count = 0; frame && entryFrame && !process.error && process.isPlausible(++count < 64 * MB); origin = { }) {
            if (auto* record = vmEntryRecord(entryFrame); frame == std::bit_cast<uintptr_t>(entryFrame) || mayBeCompiledJavaScript(entryFrame)) {
                frame = process.read<uintptr_t>(&record->m_prevTopCallFrame), entryFrame = process(record->m_prevTopEntryFrame);
                TRY_VOID(visit(frame, nullptr, JSValue()));
                continue;
            }
            for (auto& level : blockAt(frame).isPython ? levelsAt(frame, origin ? *origin : callSiteOf(frame)).mutableSpan() : std::span<Level>())
                TRY_VOID(visit(frame, &level, level.generator.offset ? JSValue::decode(peek(frame + level.generator.offset * sizeof(Register))) : level.generator.constant));
            process.isPlausible(std::exchange(frame, peek(frame)) < frame && frame <= std::bit_cast<uintptr_t>(entryFrame));
        }
    }
    void turnTo(Runtime* runtime)
    {
        vm = process(runtime->addressOfVM);
        uintptr_t start = process(vm->pythonWords[static_cast<int>(Word::CodeStart)]);
        staticCode = { start, start + process(vm->pythonWords[static_cast<int>(Word::CodeSize)]) };
    }

    Target process;
    Directory directory;
    VM* vm { nullptr };
    std::optional<Registers> ownRegisters;
    Range staticCode;
    Copies<uint32_t> staticFunctions;
    Findings<uintptr_t, unsigned> handlers;
    Findings<CodeBlock*, Block> blocks;
    Findings<PyCode*, Copies<uint8_t>> lineTables;
    Findings<std::pair<DFG::CommonData*, unsigned>, Origin> callSites;
    Findings<std::pair<void*, unsigned>, Copies<Level, 1>> sites;
    Findings<std::pair<CodeBlock*, const void*>, MachineCode> machineCodes;
    uint64_t framesRead { 0 }, framesRemembered { 0 };
};

static constinit Range ownText;
void prepareToVisitStacks()
{
    if (Target self; prepareForErrands(), !ownText.end)
        self.open(getpid()) && self.findDirectory() ? void(ownText = self.text) : clearError();
}
static bool visitStacksFromHere(Runtime& runtime, void* context, const StackVisitor& visitor)
{
    InRuntime scope(&runtime);
    constexpr size_t size = 64 * MB;
    void* memory = ownText.end ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0) : MAP_FAILED;
    TRY(memory != MAP_FAILED);
    auto unmap = makeScopeExit([&] { munmap(memory, size); });
    SetForScope arena(MallocOfInspector::arena, std::span(static_cast<uint8_t*>(memory), size));
    Inspector self { .directory = pythonDirectory };
    self.process.open(getpid()), self.process.text = ownText, self.process.contents.reserveInitialCapacity(1024);
#if OS(DARWIN)
    self.ownRegisters = context ? std::nullopt : self.process.copyStackOf(runtime.vm);
#endif
    self.turnTo(&runtime);
    auto viewOf = [](Copies<char16_t>&& text) { return charactersAreAllASCII(text.span()) ? StringView(std::span(reinterpret_cast<Latin1Character*>(text.begin()), std::ranges::copy(text, reinterpret_cast<Latin1Character*>(text.begin())).out)) : text.span(); };
    for (auto& thread : TRY(threadsOf(self.process, &runtime, true))) {
        if (context && thread.isRunning && thread.ident == currentThreadIdent())
            self.ownRegisters = unpack(WTF::registersFromUContext(static_cast<ucontext_t*>(context)));
        TRY_OR(continue, visitor.thread(thread.ident));
        self.walk(thread, [&](uintptr_t, Inspector::Level* level, JSValue) {
            return !level || visitor.frame(viewOf(self.charactersOf(self.process(level->code->filename), 501)), self.positionOf(level->code, level->lasti).line, viewOf(self.charactersOf(self.process(level->code->name), 501)));
        });
        self.process.error = 0;
    }
    return true;
}

// Nothing changes while the thread that holds the lock is in a signal handler.
bool visitStacksAtAnyTime(Runtime& runtime, void* context, const StackVisitor& visitor)
{
    bool isDone = false;
    for (int64_t attempt = 0, holder; !isDone && attempt < 4 && (holder = holderOfLock(runtime)) && holder != nativeThreadID(); ++attempt)
        interruptForErrand(holder, [&](void* context) { isDone = holderOfLock(runtime) == holder && visitStacksFromHere(runtime, context, visitor); });
    return isDone || visitStacksFromHere(runtime, context, visitor);
}

struct PyUnwinder : PyObject, Inspector {
    PY_CELL(PyUnwinder, PyObject)
    PY_FIELDS(PyList*, kept)
    using Inspector::inherits, Inspector::vm;
    void willDie() { process.resumeAll(); }
    bool needsFinalizing() const { return isPaused; }
    JSValue keep(JSValue value) { return kept->append(value), value; }
    Failure fail(const char* text) { return explains ? explain(ty().RuntimeError, text) : Failure(); }
    JSString* textOf(JSValue value, ssize limit)
    {
        Str result(newStr(String(StringImpl::create8BitIfPossible(charactersOf(value, limit).span()))));
        return result.substring(0, std::min(limit, result.size()));
    }
    JSValue frameAt(PyCode* code, int lasti)
    {
        JSValue& result = frames[{ code, lasti }];
        auto [entry, isNew] = names.try_emplace(code);
        if (++(isNew ? codeMisses : codeHits); isNew)
            entry->second = { keep(textOf(process(code->filename), 1024)), keep(textOf(process(code->qualname), 1024)) };
        TRY_OR(return result, !result);
        auto describe = [](auto position) { return newStructSequence(TYPE(LocationInfo), { pyInt(position.line), pyInt(position.endLine), pyInt(position.column), pyInt(position.endColumn) }); };
        bool hasLines = process(process(code->lineTable)->byteCount) <= static_cast<ssize>(64 * KB);
        return result = keep(newStructSequence(TYPE(RemoteFrameInfo), { entry->second.first, hasLines ? describe(positionOf(code, lasti)) : None, entry->second.second, hasLines && showsOpcodes ? pyInt(process(process(code->code)->data()[lasti])) : None }));
    }
    // An empty frame stands for native code.
    void walk(const RemoteThread& thread, const auto& visit)
    {
        Inspector::walk(thread, [&](uintptr_t address, Level* level, JSValue generator) { return visit(address, level ? level->description = level->description ?: frameAt(level->code, level->lasti) : JSValue(), generator); });
    }
    PyList* framesOf(const RemoteThread& thread, Runtime* runtime)
    {
        PyList* result = newList();
        bool followsNativeCode = false;
        uintptr_t collectingFrame = showsCollector && process(runtime->collectingThread) == thread.serialNumber ? process.read<uintptr_t>(&runtime->collectingFrame) : 0;
        auto mark = [&](JSString* name) { result->append(newStructSequence(TYPE(RemoteFrameInfo), { STR("~"), None, name, None })); };
        uint64_t read = framesRead, remembered = framesRemembered;
        walk(thread, [&](uintptr_t address, JSValue frame, JSValue) {
            if (!frame)
                return followsNativeCode = result->size(), true;
            if (collectingFrame && address >= collectingFrame)
                mark(STR("<GC>")), followsNativeCode = collectingFrame = 0;
            if (std::exchange(followsNativeCode, false) && showsNativeCode)
                mark(STR("<native>"));
            return result->append(frame), result->size() < maxDepth;
        });
        (read == framesRead ? fullHits : remembered == framesRemembered ? misses : partialHits) += cachesFrames;
        return result->size() < maxDepth ? result : (runtimeError("Too many stack frames (possible infinite loop)"), fail("Frame chain iteration limit exceeded"));
    }

    // Nothing changes while the thread that holds the lock is stopped, or nobody takes it.
    JSValue whileStill(Runtime* runtime, const auto& inspect)
    {
        auto resume = [&] { isPaused ? void() : process.resumeAll(); };
        auto resumeAtEnd = makeScopeExit(resume);
        for (int attempt = 0; attempt < 32; ++attempt) {
            RemoteLock lock = lockOf(process, runtime);
            states.shrink(0);
            for (auto& thread : mode == CPU || mode == All ? threadsOf(process, runtime).value_or(Copies<RemoteThread> { }) : Copies<RemoteThread> { })
                states.append({ thread.nativeID, process.stateOf(thread.nativeID) });
            if (ownRegisters.reset(); process.pid == getpid())
                whileRegistered(runtime, [&] { ownRegisters = process.copyStackOf(runtime->vm); });
            else if ((lock.isHeld || attempt) && !isPaused)
                process.stop(lock.lastHolder), process.forget();
            if (uint64_t expected = lock.lastHolder; (lock = lockOf(process, runtime)).isHeld && lock.lastHolder != expected)
                continue;
            turnTo(runtime);
            if (unsigned count = process(vm->codeCreationCount); std::exchange(creationCounts[vm], count) != count || kept->size() > static_cast<ssize>(MB))
                forgetCode();
            auto threads = threadsOf(process, runtime);
            JSValue result = threads ? inspect(*threads) : JSValue();
            if (process.error)
                forgetCode(), clearError(), result = { }, process.check(), attempt < 4 && !isPaused && !isFatal() ? threads.reset() : void();
            if (threads && (lock.isHeld || (!result && isFatal()) || (process.forget(), lock == lockOf(process, runtime))))
                return result;
            clearError();
            if (!threads)
                resume(), Thread::yield(), process.forget();
        }
        return runtimeError("Incomplete sample: the threads keep changing");
    }
    void forgetCode() { blocks.clear(), lineTables.clear(), names.clear(), frames.clear(), callSites.clear(), sites.clear(), machineCodes.clear(), kept = newList(), ++invalidations; }
    std::optional<Copies<Runtime*>> start()
    {
        process.forget(), directory = process(*process.remote);
        auto result = process.interpreters();
        result.removeAllMatching([&](Runtime* runtime) { return process(runtime->id) > newestInterpreter || !process(runtime->globalLock); });
        TRY(process.check() || fail("Failed to read interpreter state buffer"));
        return result.reverse(), result;
    }

    // Tasks

    PyGenerator* coroutineBehind(JSValue value)
    {
        bool isDirect = process.typeOf(value) == PyGeneratorType;
        auto* generator = TRY(isDirect ? static_cast<PyGenerator*>(value.asCell()) : inherits(value, directory.awaitable) ? generatorOfAwaitable(process, value.asCell()) : nullptr);
        return process(process(generator->code)->flags) & (isDirect ? CO_COROUTINE : CO_ASYNC_GENERATOR) ? generator : nullptr;
    }
    JSValue describeWaiter(JSValue waiter, const Copies<RemoteThread>& threads)
    {
        PyList* stack = newList();
        for (JSValue next = inherits(waiter, directory.task) ? taskAt(process, std::bit_cast<PyTask*>(waiter)).coroutine : JSValue(); auto* generator = coroutineBehind(std::exchange(next, { }));) {
            TRY(stack->size() < maxDepth || runtimeError("Too many coroutine frames (possible infinite loop)"));
            PyCode* code = process(generator->code);
            if (int state = process.read<int>(&generator->state); state == PyGenerator::Running) {
                for (auto& thread : threads)
                    walk(thread, [&](uintptr_t, JSValue frame, JSValue running) { return running != generator || !stack->append(frame); });
            } else if (state == PyGenerator::Created)
                stack->append(frameAt(code, process(code->firstTraceable) * 2 - 2));
            else if (state > 0) {
                auto yield = process(reinterpret_cast<LinkedCode::Yield*>(process(process(process(generator->resumeFunction)->linked)->yields)->data())[state]);
                stack->append(frameAt(code, (yield.unit + 1) * 2));
                next = yield.isDelegating ? process(generator->slots()[process.read<int>(&process(code->localNames)->length) + yield.depth - 2]) : JSValue();
            }
        }
        return stack->reverse(), newStructSequence(TYPE(CoroInfo), { stack, pyInt(JSValue::encode(waiter)) });
    }
    PyTuple* describeTask(JSValue task, const Copies<RemoteThread>& threads)
    {
        TRY(inherits(task, directory.task) || runtimeError("Invalid task name object"));
        auto fields = taskAt(process, std::bit_cast<PyTask*>(task));
        PyList* waiters = newList();
        auto* set = process.typeOf(fields.awaitedBy) == PySetType ? static_cast<PySet*>(fields.awaitedBy.asCell()) : nullptr;
        for (auto& entry : set ? process.items(process(set->table), process(set->mask) + 1) : Copies<SetEntry> { SetEntry { fields.awaitedBy, 0 } })
            entry.key && waiters->append(TRY(describeWaiter(entry.key, threads)));
        return newStructSequence(TYPE(TaskInfo), { pyInt(JSValue::encode(task)), fields.name.isNumber() ? format("Task-%S", fields.name) : textOf(fields.name, 255), listOf(TRY(describeWaiter(task, threads))), waiters });
    }

    Vector<std::pair<uint64_t, char>> states;
    std::map<VM*, unsigned> creationCounts;
    std::map<PyCode*, std::pair<JSValue, JSValue>> names;
    std::map<std::pair<PyCode*, int>, JSValue> frames;
    int64_t newestInterpreter { INT64_MAX };
    int mode { Wall };
    bool showsAllThreads, showsActiveThread, explains, skipsThreads, showsNativeCode, showsCollector, showsOpcodes, cachesFrames, hasStatistics, isPaused { false };
    uint64_t samples { 0 }, fullHits { 0 }, partialHits { 0 }, misses { 0 }, codeHits { 0 }, codeMisses { 0 }, invalidations { 0 };
};
PY_TYPE(unwinder, "_remote_debugging.RemoteUnwinder", PyUnwinder, object)
INIT(unwinder, "(pid, *, all_threads=False, only_active_thread=False, mode=0, debug=False, skip_non_matching_threads=True, native=False, gc=False, opcodes=False, cache_frames=False, stats=False)")(PyUnwinder* self, int pid,
    bool allThreads, bool activeThread, int mode, bool explains, bool skips, bool native, bool collector, bool opcodes, bool caches, bool statistics)
{
    TRY(!allThreads || !activeThread || valueError("all_threads and only_active_thread cannot both be True"));
    self->showsAllThreads = allThreads, self->showsActiveThread = activeThread, self->mode = mode, self->explains = explains, self->skipsThreads = skips;
    self->showsNativeCode = native, self->showsCollector = collector, self->showsOpcodes = opcodes, self->cachesFrames = caches, self->hasStatistics = statistics, self->isPaused = false;
    std::destroy_at(&self->process), std::construct_at(&self->process), self->forgetCode(), self->newestInterpreter = INT64_MAX;
    TRY(self->process.attach(pid, explains, "attach", true));
    auto interpreters = TRY(self->start());
    TRY(!interpreters.isEmpty() || runtimeError("No interpreter state found") || self->fail("Failed to populate initial state data"));
    return self->newestInterpreter = self->process(interpreters[0]->id), true;
}
DEF(unwinder, get_stack_trace)(PyUnwinder* self)
{
    ++self->samples;
    PyList* result = newList();
    for (Runtime* runtime : TRY(self->start())) {
        JSValue threads = TRY(self->whileStill(runtime, [&](auto& all) -> JSValue {
            PyList* shown = newList();
            for (auto& thread : all) {
                auto found = std::ranges::find(self->states, thread.nativeID, &std::pair<uint64_t, char>::first);
                char state = found == self->states.end() ? 0 : found->second;
                int status = (thread.holdsLock ? HasLock : thread.wantsLock * WantsLock) | thread.hasException * HasException | thread.isMain * IsMain | (state == 'R' ? IsOnCPU : state && strchr("SDTZI", state) ? 0 : IsUnknown);
                int needed = !self->skipsThreads ? 0 : self->mode == CPU ? IsOnCPU : self->mode == GIL ? HasLock : self->mode == Exceptions ? HasException : 0;
                if ((status & needed) == needed && (self->showsActiveThread ? thread.holdsLock : self->showsAllThreads || thread.isMain))
                    shown->append(newStructSequence(TYPE(ThreadInfo), { pyInt(thread.nativeID), pyInt(status), TRY_OR(return self->fail("Failed to unwind stack for thread"), self->framesOf(thread, runtime)) }));
            }
            return std::ranges::any_of(all, [&](auto& thread) { return self->showsActiveThread ? thread.holdsLock : self->showsAllThreads || thread.isMain; }) || self->showsAllThreads ? shown : None;
        }));
        if (!isNone(threads) && result->append(newStructSequence(TYPE(InterpreterInfo), { pyInt(self->process(runtime->id)), threads })) && !self->showsAllThreads)
            break;
    }
    return result;
}
DEF(unwinder, get_all_awaited_by)(PyUnwinder* self)
{
    auto interpreters = TRY(self->start());
    return interpreters.isEmpty() ? runtimeError("No interpreter state found") : self->whileStill(interpreters[0], [&](auto& threads) -> JSValue {
        PyList* result = newList();
        for (size_t i = 0; i <= threads.size(); ++i)
            result->append(newStructSequence(TYPE(AwaitedInfo), { pyInt(i < threads.size() ? threads[i].nativeID : 0), newList() }));
        Vector<PyTask*> tasks;
        for (PyTask* task = self->process(interpreters[0]->firstTask); task; task = taskAt(self->process, task).next)
            tasks.append(TRY(tasks.size() < 64 * KB * result->size() ? task : runtimeError("Task list appears corrupted")));
        for (PyTask* task : tasks | std::views::reverse)
            asList(asTuple(result->at(std::ranges::find(threads, taskAt(self->process, task).creator, &RemoteThread::serialNumber) - threads.begin()))->at(1))->append(TRY(self->describeTask(std::bit_cast<JSValue>(task), threads)));
        return result;
    });
}
DEF(unwinder, get_async_stack_trace)(PyUnwinder* self)
{
    auto interpreters = TRY(self->start());
    return interpreters.isEmpty() ? runtimeError("No interpreter state found") : self->whileStill(interpreters[0], [&](auto& threads) -> JSValue {
        PyList* result = newList();
        for (auto& thread : threads) {
            JSValue task = TRY_OR(continue, self->process(thread.state->runningLoop) ? self->process(thread.state->runningTask) : JSValue());
            PyList *tasks = listOf(TRY(self->describeTask(task, { }))), *stack = asList(asTuple(asList(asTuple(tasks->at(0))->at(2))->at(0))->at(0));
            JSValue coroutine = self->coroutineBehind(taskAt(self->process, std::bit_cast<PyTask*>(task)).coroutine);
            stack->resize(0);
            self->walk(thread, [&](uintptr_t, JSValue frame, JSValue generator) { return !frame || (stack->append(frame) && (!generator || generator != coroutine) && stack->size() <= maxDepth); });
            TRY(stack->size() <= maxDepth || runtimeError("Too many async stack frames (possible infinite loop)"));
            for (ssize i = 0; i < tasks->size(); ++i) {
                for (JSValue waiter : asList(asTuple(tasks->at(i))->at(3))->span())
                    tasks->append(TRY(tasks->size() < 1 << 14 ? self->describeTask(JSValue::decode(*toInt64(asTuple(waiter)->at(1))), threads) : runtimeError("Too many task waiters (possible infinite loop)")));
            }
            result->append(newStructSequence(TYPE(AwaitedInfo), { pyInt(thread.nativeID), tasks }));
        }
        return result;
    });
}
DEF(unwinder, get_stats)(PyUnwinder* self)
{
    TRY(self->hasStatistics || runtimeError("Statistics collection was not enabled. Create RemoteUnwinder with stats=True to collect statistics."));
    auto& process = self->process;
    return dictOfPairs({ { "total_samples", pyInt(self->samples) }, { "frame_cache_hits", pyInt(self->fullHits) }, { "frame_cache_misses", pyInt(self->misses) }, { "frame_cache_partial_hits", pyInt(self->partialHits) },
        { "frames_read_from_cache", pyInt(self->framesRemembered) }, { "frames_read_from_memory", pyInt(self->framesRead) }, { "memory_reads", pyInt(process.readCount) }, { "memory_bytes_read", pyInt(process.byteCount) },
        { "code_object_cache_hits", pyInt(self->codeHits) }, { "code_object_cache_misses", pyInt(self->codeMisses) }, { "stale_cache_invalidations", pyInt(self->invalidations) }, { "batched_read_attempts", pyInt(process.batchCount) },
        { "batched_read_successes", pyInt(process.goodBatchCount) }, { "batched_read_misses", pyInt(process.batchCount - process.goodBatchCount) }, { "batched_read_segments_requested", pyInt(process.requestedPageCount) },
        { "batched_read_segments_completed", pyInt(process.deliveredPageCount) }, { "frame_cache_hit_rate", percentage(self->fullHits + self->partialHits, self->fullHits + self->partialHits + self->misses) },
        { "code_object_cache_hit_rate", percentage(self->codeHits, self->codeHits + self->codeMisses) }, { "batched_read_success_rate", percentage(process.goodBatchCount, process.batchCount) },
        { "batched_read_segment_completion_rate", percentage(process.deliveredPageCount, process.requestedPageCount) } });
}
DEF(unwinder, pause_threads)(PyUnwinder* self) { return self->isPaused ? False : (self->isPaused = self->process.stopAll()) ? watch(self), True : JSValue(); }
DEF(unwinder, resume_threads)(PyUnwinder* self) { return self->process.resumeAll(), pyBool(std::exchange(self->isPaused, false)); }

static JSValue collectionsOf(Target& process, bool ofAll)
{
    PyList* result = newList();
    process.forget();
    for (Runtime* runtime : process.interpreters() | std::views::reverse) {
        TRY_OR(continue, ofAll || !process(runtime->id));
        Runtime::Collections all;
        auto isStable = [&] {
            unsigned version = process(runtime->collections.version);
            process.forget(), all = process(runtime->collections), process.forget();
            return !(version & 1) && version == process(runtime->collections.version);
        };
        TRY(isStable() || isStable() || runtimeError("GC stats changed while being read; retry later"));
        for (int generation : { 0, 1, 2 }) {
            for (auto& totals : all.of(generation)) {
                result->append(newStructSequence(TYPE(GCStatsInfo), { pyInt(generation), pyInt(process(runtime->id)), pyInt(totals.start), pyInt(totals.stop), pyInt(totals.collections), pyInt(totals.collected), pyInt(totals.uncollectable),
                    pyInt(totals.candidates), pyInt(totals.heapSize), pyFloat(totals.duration) }));
            }
        }
    }
    return process.check() ? result : nullptr;
}
struct PyGCMonitor : PyObject {
    PY_CELL(PyGCMonitor, PyObject)
    Target process;
};
PY_TYPE(gcMonitor, "_remote_debugging.GCMonitor", PyGCMonitor, object)
INIT(gcMonitor, "(pid, *, debug=False)")(PyGCMonitor* self, int pid, bool explains) { return std::destroy_at(&self->process), std::construct_at(&self->process)->attach(pid, explains, "attach", true); }
DEF(gcMonitor, get_gc_stats)(PyGCMonitor* self, bool ofAll) { return collectionsOf(self->process, ofAll); }

// Files of samples

enum Encoding : uint8_t { Repeat, Full, Suffix, PopPush };
constexpr uint32_t magicNumber = 0x54414348, maxStackDepth = 256;
constexpr size_t headerSize = 64, footerSize = 32, statisticsSize = 56;
using FrameEntry = std::array<int32_t, 7>; // File, function, line, last line, column, last column, opcode.
struct SampledThread {
    std::pair<uint64_t, uint32_t> id;
    uint64_t time;
    Vector<uint32_t> stack { };
    Vector<uint8_t> repetitions { };
    uint32_t repetitionCount { 0 };
};
struct Samples {
    uint64_t startTime, interval, count { 0 };
    int compression, mode, features;
    std::optional<std::array<double, 4>> statistics { };
    uint32_t present { 0 }; // Which of the last two.
    Vector<FrameEntry> frames { };
    SegmentedVector<SampledThread, 8> threads { };
    uint64_t records[4] { }, repeated { 0 };
    SampledThread* find(std::pair<uint64_t, uint32_t> id)
    {
        for (auto& thread : threads)
            TRY_OR(return &thread, thread.id != id);
        return nullptr;
    }
    PyDict* describeRecords(uint64_t total)
    {
        return dictOfPairs({ { "repeat_records", pyInt(records[Repeat]) }, { "repeat_samples", pyInt(repeated) }, { "full_records", pyInt(records[Full]) }, { "suffix_records", pyInt(records[Suffix]) },
            { "pop_push_records", pyInt(records[PopPush]) }, { "total_records", pyInt(records[0] + records[1] + records[2] + records[3]) }, { "total_samples", pyInt(total) } });
    }
};
static void appendAll(Vector<uint8_t>& bytes, auto... numbers) { (bytes.append(asByteSpan(numbers)), ...); }
static Failure insteadOfError(PyType* type, const char* text) { return errorMatches(ty().MemoryError) ? Failure() : raise(type, text, takeError()); }

struct PySampleWriter : PyObject {
    PY_CELL(PySampleWriter, PyObject)
    PY_FIELDS(PyDict*, strings, JSValue, compressor)
    ~PySampleWriter() { file && fclose(file); }
    void willDie() { samples.reset(), file && fclose(std::exchange(file, nullptr)); }
    bool needsFinalizing() const { return file; }
    bool isOpen() { return samples || valueError("Writer is closed"); }
    bool write(Bytes bytes) { return allowingThreads([&] { return fwrite(bytes.data(), 1, bytes.size(), file); }) == bytes.size() || osError(); }
    bool flush(bool isLast)
    {
        auto bytes = std::exchange(buffer, { });
        byteCount += bytes.size();
        return write(compressor ? asBytesObject(TRY_OR(return insteadOfError(ty().OSError, "zstd compression error: %S"), callMethod(compressor, ID(compress), newBytes(bytes), pyInt(isLast * 2))))->span() : bytes.span());
    }
    void flushRepetitions(SampledThread& thread)
    {
        TRY_VOID(thread.repetitionCount);
        appendAll(buffer, thread.id.first, thread.id.second, Repeat), appendVarint(buffer, thread.repetitionCount), buffer.appendVector(thread.repetitions), thread.repetitions.shrink(0);
        ++samples->records[Repeat], samples->repeated += thread.repetitionCount, framesSaved += std::exchange(thread.repetitionCount, 0) * thread.stack.size();
    }
    std::optional<int32_t> indexOf(JSValue string)
    {
        TRY(isStr(string) || badArgument());
        if (JSValue found = TRY(strings->find(string)))
            return found.asInt32();
        CString text = TRY(utf8(string));
        appendVarint(stringTable, text.view().size()), stringTable.append(bytesOf(text.view()));
        return TRY(strings->set(string, pyInt(strings->size()))), strings->size() - 1;
    }
    static PyTuple* fieldsOf(JSValue value, ssize count) { return isTuple(value) && asTuple(value)->size() >= count ? asTuple(value) : badInternalCall(); }
    static PyTuple* itemsOf(JSValue value) { return isList(value) ? newTuple(asList(value)->span()) : badInternalCall(); }
    bool add(PyTuple* info, uint32_t interpreter, uint64_t time)
    {
        std::pair id { TRY(isInt(info->at(0)) ? toUInt64(info->at(0), "unsigned long long") : typeError("an integer is required")), interpreter };
        uint8_t status = TRY(toInt64(info->at(1)));
        auto& thread = *(samples->find(id) ?: &samples->threads.alloc(SampledThread { id, samples->startTime }));
        Vector<uint32_t> stack;
        for (JSValue item : TRY(itemsOf(info->at(2)))->span() | std::views::take(maxStackDepth)) {
            PyTuple *frame = TRY(fieldsOf(item, 4)), *location = isNone(frame->at(1)) ? nullptr : TRY(fieldsOf(frame->at(1), 4));
            auto number = [](JSValue value) -> int64_t { return TRY_OR(return (clearError(), -1), toInt64(value)); };
            auto part = [&](int i) -> int32_t { return location ? number(location->at(i)) : -1; };
            FrameEntry entry { TRY(indexOf(frame->at(0))), TRY(indexOf(frame->at(2))), part(0), part(1), part(2), part(3), static_cast<int32_t>(std::min<uint64_t>(number(frame->at(3)), 255)) };
            if (auto [found, isNew] = frameNumbers.try_emplace(entry, samples->frames.size()); stack.append(found->second), isNew)
                samples->frames.append(entry);
        }
        uint64_t elapsed = time - std::exchange(thread.time, time);
        if (++samples->count; stack == thread.stack) {
            if (thread.repetitions.size() + 11 > 16 * KB)
                flushRepetitions(thread);
            appendVarint(thread.repetitions, elapsed), thread.repetitions.append(status), ++thread.repetitionCount;
        } else {
            flushRepetitions(thread);
            size_t pushed = stack.rend() - std::ranges::mismatch(stack | std::views::reverse, thread.stack | std::views::reverse).in1, shared = stack.size() - pushed, popped = thread.stack.size() - shared;
            Encoding encoding = !shared ? Full : !popped ? Suffix : shared < stack.size() / 2 ? Full : PopPush;
            appendAll(buffer, id.first, id.second, encoding), appendVarint(buffer, elapsed), buffer.append(status);
            encoding == Full ? void(pushed = stack.size()) : appendVarint(buffer, encoding == Suffix ? shared : popped);
            appendVarint(buffer, pushed);
            for (uint32_t frame : stack.span().first(pushed))
                appendVarint(buffer, frame);
            ++samples->records[encoding], framesWritten += pushed, framesSaved += stack.size() - pushed, thread.stack = WTF::move(stack);
        }
        return buffer.size() < 512 * KB || flush(false);
    }
    bool finish()
    {
        TRY(std::exchange(state, Broken) != Broken || valueError("Writer is broken"));
        for (auto& thread : samples->threads)
            flushRepetitions(thread);
        TRY(flush(true));
        uint64_t stringsAt = ftello(file), framesAt = stringsAt + stringTable.size();
        Vector<uint8_t> header, &rest = stringTable;
        for (auto [file, function, line, lastLine, column, lastColumn, opcode] : samples->frames) {
            appendVarint(rest, file), appendVarint(rest, function);
            for (auto [first, last] : { std::pair { line, lastLine }, { column, lastColumn } })
                appendSignedVarint(rest, first), appendSignedVarint(rest, first != -1 && last != -1 ? static_cast<uint32_t>(last) - first : 0);
            rest.append(opcode);
        }
        if (samples->statistics)
            appendAll(rest, *samples->statistics, samples->present, 0), rest.append(bytesOf("TACHSTAT")), appendAll(rest, 1, uint32_t { statisticsSize });
        appendAll(rest, static_cast<uint32_t>(strings->size()), static_cast<uint32_t>(samples->frames.size()), stringsAt + rest.size() + footerSize, 0, 0, 0, 0);
        appendAll(header, magicNumber, 1, std::byteswap(pythonDirectory.version & ~0xff), samples->startTime, samples->interval, samples->count, static_cast<uint32_t>(samples->threads.size()), stringsAt, framesAt, samples->compression,
            (samples->mode + 1) | (samples->features < 0 ? 0 : 8 | samples->features << 4));
        TRY((stringsAt != UINT64_MAX || osError()) && write(rest) && (!fseeko(file, 0, SEEK_SET) || osError()) && write(header) && (!fclose(std::exchange(file, nullptr)) || osError()));
        return finalCount = samples->count, willDie(), true;
    }
    std::optional<Samples> samples;
    FILE* file { nullptr };
    enum { Open, IsFull, Broken } state { Open };
    Vector<uint8_t> buffer, stringTable;
    std::map<FrameEntry, uint32_t> frameNumbers;
    uint64_t finalCount { 0 }, framesWritten, framesSaved, byteCount;
};
PY_TYPE(sampleWriter, "_remote_debugging.BinaryWriter", PySampleWriter, object)
INIT(sampleWriter, "(filename, sample_interval_us, start_time_us, *, compression=0, mode=-1, capture_features=-1)")(PySampleWriter* self, JSValue path, uint64_t interval, uint64_t startTime, int compression, int mode, int features)
{
    TRY(((mode >= -1 && mode <= Exceptions) || valueError("invalid profiling mode")) && ((features >= -1 && features <= 0x1f) || valueError("invalid capture features")));
    self->willDie(), self->buffer.clear(), self->stringTable.clear(), self->frameNumbers.clear(), self->framesWritten = self->framesSaved = self->byteCount = 0, self->state = self->Open;
    self->strings = newDict(), self->compressor = compression == 1 ? TRY(callIn(ID(_zstd), ID(ZstdCompressor), pyInt(5))) : JSValue();
    self->file = TRY(openStream(path, "wb"));
    watch(self);
    return self->write(std::array<uint8_t, headerSize> { }) && (self->samples.emplace(startTime, interval, 0, compression, mode, features), true);
}
DEF(sampleWriter, write_sample)(PySampleWriter* self, JSValue interpreters, uint64_t time)
{
    TRY(self->isOpen() && (std::exchange(self->state, self->Broken) != self->Broken || valueError("Writer is broken")) && (isList(interpreters) || typeError("stack_frames must be a list")));
    for (JSValue item : *self->itemsOf(interpreters)) {
        PyTuple* info = TRY(self->fieldsOf(item, 2));
        uint64_t id = TRY(isInt(info->at(0)) ? toUInt64(info->at(0), "unsigned long long") : typeError("an integer is required"));
        if (id > UINT32_MAX)
            return self->state = self->IsFull, overflowError("interpreter_id %llu exceeds maximum value %u", id, UINT32_MAX);
        for (JSValue thread : *TRY(self->itemsOf(info->at(1))))
            TRY(self->add(TRY(self->fieldsOf(thread, 3)), id, time));
    }
    return self->state = self->Open, None;
}
DEF(sampleWriter, set_stats)(PySampleWriter* self, double duration, double rate, JSValue errorRate, JSValue missed)
{
    TRY(self->isOpen());
    std::array values { duration, rate, isNone(errorRate) ? 0 : TRY(toDouble(errorRate)), isNone(missed) ? 0 : TRY(toDouble(missed)) };
    for (int i = 0; const char* name : { "duration", "sample rate", "error rate" })
        TRY((std::isfinite(values[i]) && values[i++] >= 0) || valueError("%s must be a finite non-negative value", name));
    TRY((std::isfinite(values[3]) || valueError("missed samples must be a finite value")) && self->isOpen());
    return self->samples->statistics = values, self->samples->present = !isNone(errorRate) | !isNone(missed) << 1, None;
}
DEF(sampleWriter, finalize)(PySampleWriter* self) { return self->samples ? noneIf(self->finish()) : valueError("Writer is already closed"); }
DEF(sampleWriter, close)(PySampleWriter* self) { return self->willDie(), None; }
DEF(sampleWriter, __enter__)(PySampleWriter* self) { return self; }
DEF(sampleWriter, __exit__)(PySampleWriter* self, JSValue, JSValue, JSValue)
{
    bool succeeded = !self->samples || self->state == self->Broken || self->finish();
    return self->willDie(), succeeded ? False : JSValue();
}
DEF(sampleWriter, get_stats)(PySampleWriter* self)
{
    PyDict* result = TRY(self->isOpen() ? self->samples->describeRecords(self->samples->count) : nullptr);
    return result->update(dictOfPairs({ { "total_frames_written", pyInt(self->framesWritten) }, { "frames_saved", pyInt(self->framesSaved) }, { "bytes_written", pyInt(self->byteCount + self->buffer.size()) },
        { "frame_compression_pct", pyFloat(self->framesSaved ? static_cast<double>(self->framesSaved) / (self->framesWritten + self->framesSaved) * 100 : 0) } })), result;
}
GETTER(sampleWriter, total_samples)(PySampleWriter* self) { return pyInt(self->samples ? self->samples->count : self->finalCount); }
GETTER(sampleWriter, limit_reached)(PySampleWriter* self) { return pyBool(self->samples && self->state == self->IsFull); }

struct PySampleReader : PyObject {
    PY_CELL(PySampleReader, PyObject)
    PY_FIELDS(PyList*, strings, PyBytes*, data)
    bool isOpen() { return data || valueError("Reader is closed"); }
    template<typename T> T take(Bytes& bytes) { return isSwapped ? std::byteswap(WTF::unalignedLoad<T>(consumeSpan(bytes, sizeof(T)).data())) : WTF::unalignedLoad<T>(consumeSpan(bytes, sizeof(T)).data()); }
    static bool checkCount(const char* what, uint32_t count, Bytes room, size_t size) { return count <= room.size() / size || valueError("Invalid %s count %u exceeds maximum possible %zu", what, count, room.size() / size); }
    bool readStatistics(Bytes file)
    {
        Bytes end = file.last(8);
        TRY_OR(return true, textOf(file.last(16).first(8)) == "TACHSTAT");
        uint32_t version = take<uint32_t>(end), size = take<uint32_t>(end);
        TRY((size >= 32 && size <= file.size()) || valueError("Invalid profiling statistics size"));
        TRY_OR(return true, version == 1);
        auto& values = samples->statistics.emplace();
        file = file.last(size);
        for (double& value : std::span(values).first(size < statisticsSize ? 2 : 4))
            value = std::bit_cast<double>(take<uint64_t>(file));
        samples->present = size < statisticsSize ? 0 : take<uint32_t>(file);
        for (int i = 0; i < 4; ++i)
            TRY(!((samples->present << 2 | 3) >> i & 1) || (std::isfinite(values[i]) && (i == 3 || values[i] >= 0)) || valueError("Invalid profiling statistics values"));
        return true;
    }
    bool parse(Bytes file)
    {
        TRY(file.size() >= headerSize || valueError("File too small for header"));
        Bytes header = file, footer = file.last(footerSize);
        uint32_t magic = (isSwapped = false, take<uint32_t>(header)), own = pythonDirectory.version;
        TRY(magic == magicNumber || (isSwapped = magic == std::byteswap(magicNumber)) || valueError("Invalid magic number: 0x%08x", magic));
        uint32_t format = take<uint32_t>(header);
        memcpySpan(std::span(version), consumeSpan(header, 4));
        if (format != 1) {
            return format ? valueError("Binary file was created with Python %u.%u.%u (format version %u), but this is Python %d.%d.%d (format version 1)", version[0], version[1], version[2], format, own >> 24, own >> 16 & 0xff, own >> 8 & 0xff)
                : valueError("Unsupported format version 0 (this reader supports version 1)");
        }
        uint64_t startTime = take<uint64_t>(header), interval = take<uint64_t>(header), count = take<uint64_t>(header);
        threadCount = take<uint32_t>(header);
        uint64_t stringsAt = take<uint64_t>(header), framesAt = take<uint64_t>(header);
        uint32_t compression = take<uint32_t>(header), settings = take<uint32_t>(header), stringCount = take<uint32_t>(footer), frameCount = take<uint32_t>(footer);
        TRY((settings & 7) <= Exceptions + 1 || valueError("Invalid profiling mode in header: %u", settings & 7));
        samples.emplace(startTime, interval, count, compression, (settings & 7) - 1, settings & 8 ? settings >> 4 & 0x1f : -1);
        TRY(readStatistics(file.first(file.size() - footerSize)));
        for (auto [name, offset] : { std::pair { "string", stringsAt }, { "frame", framesAt } })
            TRY(offset <= file.size() || valueError("Invalid %s table offset: %llu exceeds file size %zu", name, offset, file.size()));
        for (auto [name, offset] : { std::pair { "string", stringsAt }, { "frame", framesAt } })
            TRY(offset >= headerSize || valueError("Invalid %s table offset: %llu is before data section", name, offset));
        TRY(stringsAt <= framesAt || valueError("Invalid table offsets: string table (%llu) is after frame table (%llu)", stringsAt, framesAt));
        PyBytes* records = TRY(newBytes(file.first(stringsAt).subspan(headerSize)));
        if (compression == 1) {
            TRY(callIn(ID(_zstd), ID(get_frame_info), records) || (clearError(), valueError("Corrupted zstd frame header")));
            JSValue decompressor = TRY(callIn(ID(_zstd), ID(ZstdDecompressor)));
            records = asBytesObject(TRY_OR(return insteadOfError(ty().ValueError, "zstd decompression error: %S"), callMethod(decompressor, ID(decompress), records, pyInt(GB))));
            TRY(getAttr(decompressor, ID(eof)) == True || (records->size() == GB ? raise(ty().MemoryError, "Decompressed data exceeds maximum size") : valueError("Incomplete zstd frame: data may be truncated")));
        }
        Bytes table = file.subspan(stringsAt);
        TRY(checkCount("string", stringCount, table, 1));
        for (strings = newList(); stringCount--;) {
            size_t size = TRY_OR(return valueError("Malformed varint in string table"), takeVarint(table));
            strings->append(TRY(size <= table.size() ? decodeUTF8(consumeSpan(table, size), "replace") : valueError("String table overflow")));
        }
        for (TRY(checkCount("frame", frameCount, table = file.subspan(framesAt), 7)); frameCount--;) {
            FrameEntry frame;
            for (int i = 0; const char* name : { "filename", "funcname", "lineno", "end_lineno_delta", "column", "end_column_delta" }) {
                uint32_t value = TRY_OR(return valueError("Malformed varint in frame table (%s)", name), takeVarint(table));
                frame[i] = i < 2 ? value : !(i & 1) ? withSign(value) : frame[i - 1] == -1 ? -1 : static_cast<uint32_t>(frame[i - 1]) + withSign(value), ++i;
            }
            TRY(!table.empty() || valueError("Unexpected end of frame table (opcode)"));
            frame[6] = consume(table), samples->frames.append(frame);
        }
        return data = records, true;
    }
    bool emit(JSValue collector, SampledThread& thread, uint8_t status, PyList* times)
    {
        PoolScope scope;
        PyList* frames = newList();
        for (uint32_t index : thread.stack) {
            TRY(index < samples->frames.size() || valueError("Invalid frame index: %u", index));
            auto [file, function, line, lastLine, column, lastColumn, opcode] = samples->frames[index];
            TRY(std::max<uint32_t>(file, function) < strings->size() || valueError("Invalid string index in frame"));
            frames->append(newStructSequence(TYPE(RemoteFrameInfo), { strings->at(file), line == -1 ? None : tupleOf(pyInt(line), pyInt(lastLine), pyInt(column), pyInt(lastColumn)), strings->at(function), opcode == 255 ? None : pyInt(opcode) }));
        }
        JSValue info = newStructSequence(TYPE(InterpreterInfo), { pyInt(thread.id.second), listOf(newStructSequence(TYPE(ThreadInfo), { pyInt(thread.id.first), pyInt(status), frames })) });
        return !!callAttr(collector, ID(collect), listOf(info), times);
    }
    static bool changeStack(Vector<uint32_t>& stack, Encoding encoding, Bytes& bytes)
    {
        auto number = [&] -> std::optional<uint64_t> { return TRY_OR(return valueError("Invalid or incomplete varint in binary data"), takeVarint(bytes)); };
        uint64_t first = encoding == Full ? 0 : TRY(number()), pushed = TRY(number()), kept = encoding == PopPush ? stack.size() - std::min<size_t>(first, stack.size()) : first;
        TRY(kept <= stack.size() || valueError("Shared count %llu exceeds current stack depth %zu", kept, stack.size()));
        TRY(kept + pushed <= maxStackDepth || valueError("%s depth %llu exceeds capacity %u", encoding == Full ? "Stack" : "Final stack", kept + pushed, maxStackDepth));
        stack.removeAt(0, stack.size() - kept), stack.insertFill(0, 0, pushed);
        for (uint32_t& frame : stack.mutableSpan().first(pushed))
            frame = TRY(number());
        return true;
    }
    std::optional<Samples> samples;
    uint64_t replayed { 0 };
    uint32_t threadCount { 0 };
    uint8_t version[4];
    bool isSwapped, isReplaying { false };
};
PY_TYPE(sampleReader, "_remote_debugging.BinaryReader", PySampleReader, object)
INIT(sampleReader, "(filename)")(PySampleReader* self, JSValue path)
{
    TRY(!self->isReplaying || runtimeError("Reader is in use"));
    self->data.clear(), self->replayed = 0;
    FILE* file = TRY(openStream(path, "rb"));
    Vector<uint8_t> contents;
    for (std::array<uint8_t, 16 * KB> part; size_t size = fread(part.data(), 1, part.size(), file);)
        contents.append(std::span(part).first(size));
    bool succeeded = !ferror(file) || osError();
    return fclose(file), succeeded && self->parse(contents);
}
DEF(sampleReader, replay)(PySampleReader* self, JSValue collector, JSValue progress)
{
    TRY(self->isOpen() && (TRY(getOptionalAttr(collector, ID(collect))) || typeError("Collector must have a collect() method")) && self->isOpen());
    SetForScope isReplaying(self->isReplaying, true);
    auto& samples = *self->samples;
    uint64_t count = 0;
    auto report = [&] { return isNone(progress) || call(progress, pyInt(count), pyInt(samples.count)); };
    PyBytes* data = asBytesObject(noted(self->data));
    TRY(report());
    for (Bytes bytes = data->span(); !bytes.empty();) {
        TRY(bytes.size() >= 13 || valueError("Truncated sample data: %zu trailing bytes", bytes.size()));
        std::pair id { self->take<uint64_t>(bytes), self->take<uint32_t>(bytes) };
        if (!samples.find(id) && samples.threads.size() >= self->threadCount)
            return valueError("Invalid thread count: sample data contains more unique threads than declared in header (declared %u, found at least %zu)", self->threadCount, samples.threads.size() + 1);
        auto& thread = *(samples.find(id) ?: &samples.threads.alloc(SampledThread { id, samples.startTime }));
        auto encoding = static_cast<Encoding>(consume(bytes));
        TRY(encoding <= PopPush || valueError("Unknown stack encoding: %u", encoding));
        uint32_t size = encoding ? 1 : TRY_OR(return valueError("Malformed varint for RLE count"), takeVarint(bytes));
        if (!encoding)
            TRY(self->checkCount("RLE", size, bytes, 2)), ++samples.records[Repeat], samples.repeated += size;
        PyList* times = nullptr;
        uint8_t status = 0;
        for (uint32_t i = 0; i < size; ++i) {
            uint64_t elapsed = TRY_OR(return valueError("Malformed varint in %ssample data", encoding ? "" : "RLE "), takeVarint(bytes, UINT64_MAX));
            TRY(!bytes.empty() || valueError("Unexpected end of sample data%s", encoding ? "" : " in RLE"));
            if (times && (bytes[0] != status || times->size() >= 8192))
                TRY(self->emit(collector, thread, status, std::exchange(times, nullptr)));
            status = consume(bytes), (times = times ?: newList())->append(pyInt(thread.time += elapsed));
        }
        TRY((!encoding || (self->changeStack(thread.stack, encoding, bytes) && ++samples.records[encoding])) && (!times || self->emit(collector, thread, status, times)));
        count += size, self->replayed += size;
        TRY((encoding || count % 1000 >= size || report()) && (count % 1000 || report()));
    }
    ensureStillAliveHere(data);
    return count != samples.count ? valueError("Sample count mismatch: header declares %llu samples but replay decoded %llu", samples.count, count) : report() ? pyInt(count) : JSValue();
}
DEF(sampleReader, get_info)(PySampleReader* self)
{
    TRY(self->isOpen());
    auto& samples = *self->samples;
    auto statistic = [&](int i) { return samples.statistics && (samples.present << 2 | 3) >> i & 1 ? pyFloat((*samples.statistics)[i]) : None; };
    return dictOfPairs({ { "version", pyInt(1) }, { "python_version", tupleOf(pyInt(self->version[0]), pyInt(self->version[1]), pyInt(self->version[2])) }, { "start_time_us", pyInt(samples.startTime) }, { "sample_interval_us", pyInt(samples.interval) },
        { "sample_count", pyInt(samples.count) }, { "thread_count", pyInt(self->threadCount) }, { "string_count", pyInt(self->strings->size()) }, { "frame_count", pyInt(samples.frames.size()) }, { "compression_type", pyInt(samples.compression) },
        { "duration_sec", statistic(0) }, { "sample_rate", statistic(1) }, { "error_rate", statistic(2) }, { "missed_samples", statistic(3) }, { "mode", samples.mode < 0 ? None : pyInt(samples.mode) },
        { "capture_features", samples.features < 0 ? None : pyInt(samples.features) } });
}
DEF(sampleReader, get_stats)(PySampleReader* self)
{
    PyDict* result = TRY(self->isOpen() ? self->samples->describeRecords(self->replayed) : nullptr);
    return result->set(ID(stack_reconstructions), pyInt(self->samples->records[Full] + self->samples->records[Suffix] + self->samples->records[PopPush])), result;
}
DEF(sampleReader, close)(PySampleReader* self) { return self->data.clear(), None; }
DEF(sampleReader, __enter__)(PySampleReader* self) { return self; }
DEF(sampleReader, __exit__)(PySampleReader* self, JSValue, JSValue, JSValue) { return self->data.clear(), False; }
GETTER(sampleReader, sample_count)(PySampleReader* self) { return pyInt(self->data ? self->samples->count : 0); }
GETTER(sampleReader, sample_interval_us)(PySampleReader* self) { return pyInt(self->data ? self->samples->interval : 0); }

PY_MODULE(remote, "_remote_debugging")(PyModule* module)
{
    for (PyType* type : { TYPE(unwinder), TYPE(gcMonitor), TYPE(TaskInfo), TYPE(LocationInfo), TYPE(RemoteFrameInfo), TYPE(CoroInfo), TYPE(ThreadInfo), TYPE(InterpreterInfo), TYPE(AwaitedInfo), TYPE(GCStatsInfo), TYPE(sampleWriter), TYPE(sampleReader) })
        module->add(type);
    return addConstants(module, "PROCESS_VM_READV_SUPPORTED, THREAD_STATUS_HAS_GIL, THREAD_STATUS_ON_CPU, THREAD_STATUS_UNKNOWN, THREAD_STATUS_GIL_REQUESTED, THREAD_STATUS_HAS_EXCEPTION, THREAD_STATUS_MAIN_THREAD",
        { supportsRemoteDebugging && !isDarwin(), HasLock, IsOnCPU, IsUnknown, WantsLock, HasException, IsMain });
}
DEF(remote, zstd_available)() { return True; }
DEF(remote, get_child_pids)(int pid, bool isRecursive)
{
    Vector<int> found { pid };
    auto all = TRY(processesAndParents());
    for (size_t i = 0; i < (isRecursive ? found.size() : 1); ++i) {
        for (auto [child, parent] : all)
            parent == found[i] && found.appendIfNotContains(child);
    }
    PyList* result = newList();
    for (int child : found.subspan(1))
        result->append(pyInt(child));
    return result;
}
DEF(remote, is_python_process)(int pid)
{
    Target process;
    return pyBool((process.open(pid) && process.findDirectory()) || (clearError(), false));
}
DEF(remote, get_gc_stats)(int pid, bool ofAll)
{
    Target process;
    return process.attach(pid, true, "attach", true) ? collectionsOf(process, ofAll) : JSValue();
}

#include "PyRemoteDebugging.inc"

} // namespace JSC::Py
