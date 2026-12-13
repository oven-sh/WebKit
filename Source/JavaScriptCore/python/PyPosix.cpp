#include "config.h"
#include "PyRemoteDebugging.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sysexits.h>
#include <unistd.h>
#if OS(LINUX)
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/memfd.h>
#include <linux/sched.h>
#include <sys/sendfile.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#define getentropy(buffer, size) getrandom(buffer, size, 0)
#define memfd_create(name, flags) syscall(SYS_memfd_create, name, flags)
#else
#include <sys/mount.h>
#include <sys/socket.h>
#endif
#if OS(DARWIN)
#include <copyfile.h>
#define st_birthtim st_birthtimespec
#define st_atim st_atimespec
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec
#else
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#endif
#undef st_atime
#undef st_mtime
#undef st_ctime
#undef st_birthtime

extern "C" char** environ;

namespace JSC::Py {

// Arguments

static std::optional<int> toFd(JSValue value)
{
    TRY(!value.isBoolean() || warn(ty().RuntimeWarning, STR("bool is used as a file descriptor")));
    ssize number = TRY(toSize(value, nullptr));
    return std::in_range<int>(number) ? std::optional<int>(number) : overflowError(number > 0 ? "fd is greater than maximum" : "fd is less than minimum");
}

static const char* onDisk(const char* path);
struct Path {
    const char* chars() const { return bytes ? bytes->chars() : "."; } // May be embedded.
    operator const char*() const { return onDisk(chars()); }
    std::string real() const { return realFile(chars()); }
    JSValue wrap(std::string_view text) const { return isBytes(object) ? JSValue(newBytes(text)) : fsDecode(text); }
    bool initialize(JSValue value, Parameter parameter, bool allowsFd, bool allowsNone, bool allowsNulls = false)
    {
        const char* function = parameter.signature.name;
        const char* name = parameter.signature.names[parameter.index];
        if ((isFd = allowsFd && hasIndex(value)))
            fd = TRY(toFd(value));
        else if (!allowsNone || !isNone(value)) {
            if (!isStr(value) && !isBytes(value) && !unlessNone(typeOf(value)->lookup(ID(__fspath__))))
                return typeError("%s: %s should be string, bytes%s, not %.200s", function, name, allowsNone ? ", os.PathLike, integer or None" : allowsFd ? ", os.PathLike or integer" : " or os.PathLike", typeOf(value)->shortName());
            bytes = isBytes(value = TRY(fsPath(value))) ? asBytesObject(value) : TRY(allowsNulls ? encodeUTF8(value, "surrogatepass") : fsEncode(value));
            TRY(allowsNulls || !textOf(bytes->span()).contains('\0') || valueError("%s: embedded null character in %s", function, name));
        }
        return !!(object = value);
    }
    JSValue object { None };
    PyBytes* bytes { nullptr };
    int fd { -1 };
    bool isFd { false };
};
struct PathOrFd : Path { };
struct OptionalPath : Path { };
struct LexicalPath : Path {
    JSValue wrap(std::string_view text) const { return isBytes(object) ? JSValue(newBytes(text)) : decodeUTF8(bytesOf(text), "surrogatepass"); }
};
static bool convert(JSValue value, Path& result, Parameter parameter) { return result.initialize(value, parameter, false, false); }
static bool convert(JSValue value, PathOrFd& result, Parameter parameter) { return result.initialize(value, parameter, true, false); }
static bool convert(JSValue value, OptionalPath& result, Parameter parameter) { return result.initialize(value, parameter, true, true); }
static bool convert(JSValue value, LexicalPath& result, Parameter parameter) { return result.initialize(value, parameter, false, false, true); }

struct DirFd {
    operator int() const { return value; }
    operator JSValue() const { return pyInt(value == AT_FDCWD ? -1 : value); }
    int value { AT_FDCWD };
};
static bool convert(JSValue value, DirFd& result, Parameter)
{
    result.value = isNone(value) ? AT_FDCWD : TRY(hasIndex(value) ? toFd(value) : typeError("argument should be integer or None, not %.200s", typeOf(value)->shortName()));
    return true;
}
static bool checkCombination(const char* function, const Path& path, DirFd directory, bool follows)
{
    return !path.isFd || (directory != AT_FDCWD ? valueError("%s: can't specify dir_fd without matching path", function) : follows || valueError("%s: cannot use fd and follow_symlinks together", function));
}
static int noFollow(bool follows) { return follows ? 0 : AT_SYMLINK_NOFOLLOW; }

static std::optional<uid_t> toId(JSValue value, char kind)
{
    int overflow;
    int64_t id = TRY_OR(return (clearError(), typeError("%cid should be integer, not %.200s", kind, typeOf(value)->shortName())), toInt64(value, overflow));
    return !overflow && id >= -1 && id <= UINT32_MAX ? std::optional<uid_t>(id) : overflowError(overflow > 0 ? "%cid is greater than maximum" : "%cid is less than minimum", kind);
}
static JSValue idObject(uid_t id) { return id == UINT32_MAX ? pyInt(-1) : pyInt(id); }
template<char kind> struct Id : Masked<uid_t> { };
template<char kind> static bool convert(JSValue value, Id<kind>& result, Parameter) { return result.value = TRY(toId(value, kind)), true; }
using Uid = Id<'u'>;
using Gid = Id<'g'>;
struct Device : Masked<dev_t> { using Masked::Masked; };
static bool convert(JSValue value, Device& result, Parameter) { return result.value = (value = TRY(toIndex(value))) == pyInt(-1) ? -1 : TRY(toUInt64(value, "unsigned long long")), true; }
static JSValue deviceObject(dev_t device) { return !~device ? pyInt(-1) : pyInt(device); }

bool isThisProgram(const char* path)
{
    struct stat a, b;
    return mainRuntime->config.executable && !stat(path, &a) && !stat(mainRuntime->config.executable.data(), &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
struct StringArray {
    void append(std::string_view text) { strings.append(text); }
    char** data()
    {
        pointers = strings.map([](auto& text) { return const_cast<char*>(text.data()); });
        pointers.append(nullptr);
        return pointers.mutableSpan().data();
    }
    bool appendArguments(JSValue args, const char* what, const ScopedLambda<bool()>& checkOthers = [] { return true; })
    {
        PoolScope poolScope;
        ssize count = givesList(args) || isTuple(args) ? TRY(length(args)) : -1;
        if (count < 1)
            return count ? typeError("%s must be a tuple or list", what) : valueError("%s must not be empty", what);
        TRY(checkOthers());
        for (ssize i = 0; i < count; ++i)
            append(TRY(fsConvert(TRY(sequenceItem(args, i))))->chars());
        return strings[0].length() || valueError("%s first element cannot be empty", what);
    }
    void handTo(const char* program)
    {
        for (auto& text : strings) {
            if (isEmbedded(text) && !isThisProgram(program))
                text = std::string_view(realFile(text));
        }
    }
    bool inheritEnvironment()
    {
        JSValue own = TRY(ownVariables());
        return (isLeftToLibrary = !own) || appendEnvironment(own);
    }
    char** environment() { return isLeftToLibrary ? environ : data(); }
    bool appendEnvironment(JSValue environment)
    {
        PoolScope poolScope;
        ssize count = TRY(mappingLength(environment));
        PyList* keys = TRY(mappingKeys(environment));
        PyList* values = TRY(mappingValues(environment));
        for (ssize i = 0, mark = pool.size; i < count; ++i, drainPool(mark)) {
            JSValue value = TRY(sequenceItem(values, i));
            std::string key = TRY(fsConvert(TRY(sequenceItem(keys, i))))->chars();
            append(key + '=' + TRY(fsConvert(value))->chars());
            TRY((key.size() && key.find('=', 1) == std::string::npos) || valueError("illegal environment variable name"));
        }
        return true;
    }
    bool appendBytes(JSValue sequence)
    {
        for (ssize i = 0, count = TRY(sequenceLength(sequence)), mark = pool.size; i < count; ++i, drainPool(mark)) {
            JSValue item = TRY(count < INT_MAX ? sequenceItem(sequence, i) : memoryError());
            append(TRY(isBytes(item) ? fsConvert(item) : typeError("expected bytes, %.200s found", item))->chars());
        }
        return true;
    }
    Vector<CString> strings;
    Vector<char*> pointers;
    bool isLeftToLibrary { false };
};

#define BLOCKING(...) TRY(retryingCall([&] { return __VA_ARGS__; }))
static bool isInExecutable(std::string_view path) { return path.starts_with("/$bunfs"); }
static JSValue noneOrError(int64_t result, const Path& path = { }, const Path& other = { })
{
    if (result < 0 && errno == ENOENT && ((isInExecutable(path.chars()) && EmbeddedFile(path.chars()).size != -1) || isInExecutable(other.chars())))
        errno = EROFS;
    return result < 0 ? osError(unlessNone(path.object), unlessNone(other.object)) : None;
}
static JSValue intOrError(int64_t result) { return result < 0 ? osError() : pyInt(result); }
static int settingErrno(int error) { return -!!(errno = error); }
static JSValue readWith(ssize length, const auto& function)
{
    if (length < 0)
        return noneOrError(settingErrno(EINVAL));
    PyBytes* result = TRY(newBytes(length));
    ssize count = BLOCKING(function(result->data()));
    return count < 0 ? osError() : result->shrink(count);
}

static size_t rootLength(std::string_view);
std::string normalizedPath(std::string_view text)
{
    size_t root = rootLength(text);
    std::string result(root, '/');
    for (auto piece : text | std::views::split('/')) {
        size_t last = std::max(result.rfind('/') + 1, root);
        if (std::string_view name(piece); name == ".." && (root || (result.size() && std::string_view(result).substr(last) != "..")))
            result.resize(last - (last > root));
        else if (name.size() && name != ".")
            result.append(result.size() > root, '/').append(name);
    }
    return result.empty() ? "." : result;
}

// Where the installation has a part of the embedded files.
struct Mount {
    bool covers(std::string_view name) const { return path.size() && name.starts_with(path) && (name.size() == path.size() || name[path.size()] == '/') && !name.substr(path.size()).starts_with("/site-packages"); }
    std::string receipt() const { return path.substr(0, path.size() - strlen(name)) + "/libexec/version-of-" + tag; }
    bool isOnDisk()
    {
        if (char version[24] { }; state == Unknown)
            state = readlink(receipt().c_str(), version, sizeof(version) - 1) > 0 && version == std::to_string(embedder.versionOfLibrary()) ? OnDisk : Embedded;
        return state == OnDisk;
    }
    static bool write(const std::string& from, const std::string& name, bool (*isWanted)(std::string_view) = nullptr)
    {
        EmbeddedFile file(from.c_str());
        if (file.isDirectory())
            return (!mkdir(name.c_str(), 0755) || errno == EEXIST) && (name.ends_with("/__pycache__") || std::ranges::all_of(*file.list(), [&](auto& entry) { return (from == name && entry.first == "site-packages") || write(from + '/' + entry.first.data(), name + '/' + entry.first.data(), isWanted); }));
        if (from != name && (file.size < 0 || (isWanted && !isWanted(name)) || !access(name.c_str(), F_OK)))
            return true;
        std::string draft = name + '.' + std::to_string(nativeThreadID());
        int copy = file.writeTo(open(draft.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
        return copy >= 0 && !close(copy) && !rename(draft.c_str(), name.c_str());
    }
    void writeToDisk()
    {
        TRY_VOID(path.size() && !isOnDisk() && state != Unwritable);
        if (!strcmp(tag, "library"))
            this[1].writeToDisk(), this[2].writeToDisk();
        unlink(receipt().c_str());
        state = write(path, path) && (!symlink(std::to_string(embedder.versionOfLibrary()).c_str(), receipt().c_str()) || errno == EEXIST) ? OnDisk : Unwritable;
    }
    const char* name;
    const char* tag;
    std::string path;
    enum State { Unknown, Embedded, Unwritable, OnDisk };
    std::atomic<State> state { Unknown };
};
static std::span<Mount> mounts()
{
    static auto* all = new Mount[] { { "/lib/python3.15", "library" }, { "/include/python3.15", "headers" }, { "/lib/pkgconfig", "pkgconfig" } };
    return { all, 3 };
}
static Mount* mountOf(std::string_view path)
{
    auto found = std::ranges::find_if(mounts(), [&](auto& mount) { return mount.covers(path); });
    return found == mounts().end() ? nullptr : &*found;
}
void mountLibrary(const char* installation)
{
    static std::once_flag once;
    std::call_once(once, [&] { std::ranges::for_each(mounts(), [&](auto& mount) { mount.path = installation ? std::string(installation) + mount.name : ""; }); });
}
void writeLibraryToDisk() { mounts()[0].writeToDisk(); }
bool isEmbedded(const char* path)
{
    if (path[0] == '/' && path[1] == '$')
        return isInExecutable(path);
    return (!TRY(mountOf(path))->isOnDisk() || strstr(path, "/__pycache__")) && EmbeddedFile(path).size != -1;
}
// It can be a link to the embedder, which is no `python` by its own name.
bool isCommand(std::string_view path) { return path.ends_with("/bin/python3.15") && mounts()[0].path.size() == path.size() && mounts()[0].path.starts_with(path.substr(0, path.size() - strlen(mounts()[0].name))); }
static const char* onDisk(const char* path)
{
    if (Mount* mount = mountOf(path)) [[unlikely]]
        mount->writeToDisk();
    return path;
}
static bool isLibrary(std::string_view name) { return name.ends_with(".so") || name.ends_with(".dylib") || name.substr(name.rfind('/')).contains(".so."); }
std::string realFile(const char* path)
{
    uint64_t version;
    const char* parent = TRY_KEEPING_OR(return onDisk(path), isInExecutable(path) && EmbeddedFile(path).size != -1 ? embedder.directoryOfCopies(version) : nullptr);
    std::string from = normalizedPath(path), copies = parent + ("/bunfs-" + std::to_string(version)), copy = copies + from.substr(7), receipt = copies + "/has-libraries";
    for (size_t end = copies.size(); end != std::string::npos; end = copy.find('/', end + 1))
        mkdir(copy.substr(0, end).c_str(), 0755);
    if (isLibrary(from) && access(receipt.c_str(), F_OK) && Mount::write("/$bunfs", copies, isLibrary)) // It finds the others beside itself.
        mkdir(receipt.c_str(), 0755);
    return Mount::write(from, copy) ? copy : path;
}
char* realFileIfEmbedded(const char* path) { return isEmbedded(path) && EmbeddedFile(path).size != -1 ? strdup(realFile(path).c_str()) : nullptr; }
PyBytes* realFile(PyBytes* path) { return path && isEmbedded(path->chars()) ? newBytes(realFile(path->chars())) : path; }

static bool namesPrefix(std::string_view path) { return path.starts_with(embeddedPrefix) && !path.contains("/site-packages") && !path.ends_with(".in"); }
EmbeddedFile::EmbeddedFile(const char* name)
    : path(normalizedPath(name))
{
    std::string prefix = embeddedPrefix;
    if (Mount* mount = mountOf(path))
        prefix = path.substr(0, mount->path.size() - strlen(mount->name)), path.replace(0, prefix.size(), embeddedPrefix);
    TRY_VOID((size = embedder.findFile(path.data(), path.size(), contents, modified, isExecutable)) == -1 && namesPrefix(path));
    EmbeddedFile form((path + ".in").c_str());
    TRY_VOID(form.size >= 0);
    filledIn.resize(form.size);
    RELEASE_ASSERT(form.contents ? !!memcpy(filledIn.data(), form.contents, form.size) : embedder.readFile(form.path.data(), form.path.size(), byteCast<uint8_t>(filledIn.data()), form.size));
    for (size_t i = 0; path.ends_with(".json") && (i = prefix.find_first_of("\\\"", i)) != std::string::npos; i += 2)
        prefix.insert(i, "\\");
    for (size_t i = 0; (i = filledIn.find(embeddedPrefix, i)) != std::string::npos; i += prefix.size())
        filledIn.replace(i, strlen(embeddedPrefix), prefix);
    contents = byteCast<uint8_t>(filledIn.data()), size = filledIn.size();
}

PyBytes* EmbeddedFile::read()
{
    if (path.contains("/_sysconfigdata_")) // It tells compilers where the headers are.
        mounts()[1].writeToDisk(), mounts()[2].writeToDisk();
    PyBytes* result = TRY(contents ? newBytes(Bytes(contents, size)) : newBytes(size));
    return contents || !size || embedder.readFile(path.data(), path.size(), result->data(), size) ? result : (errno = EIO, osError(fsDecode(path)));
}

int EmbeddedFile::open(int flags)
{
    if ((flags & O_ACCMODE) != O_RDONLY || size < 0 || (flags & O_DIRECTORY))
        return settingErrno(isDirectory() ? EISDIR : size < 0 && !(flags & O_CREAT) ? ENOENT : flags & O_DIRECTORY ? ENOTDIR : EROFS);
#if OS(LINUX)
    int file = memfd_create(path.c_str() + path.rfind('/') + 1, flags & O_CLOEXEC ? MFD_CLOEXEC : 0);
#else
    std::string name = std::string(getenv("TMPDIR") ?: "/tmp") + "/.bunfs-XXXXXX";
    int file = mkostemp(name.data(), flags & O_CLOEXEC);
    unlink(name.c_str());
#endif
    return writeTo(file);
}

int EmbeddedFile::writeTo(int file)
{
    Vector<uint8_t> buffer(contents ? 0 : size);
    bool isRead = contents || !size || embedder.readFile(path.data(), path.size(), buffer.begin(), size);
    struct stat status;
    return file < 0 || (isRead && pwrite(file, contents ?: buffer.begin(), size, 0) == size && !stat(status) && !fchmod(file, status.st_mode & 0555) && !futimens(file, std::array { timespec { 0, UTIME_OMIT }, status.st_mtim }.data())) ? file : (close(file), settingErrno(isRead ? ENOSPC : EIO));
}

int EmbeddedFile::stat(struct stat& status)
{
    status = { };
    status.st_mode = (isDirectory() ? S_IFDIR | 0555 : S_IFREG | (isExecutable ? 0555 : 0444)) | (namesPrefix(path) ? 0 : 0200);
    status.st_ino = std::hash<std::string>()(path) >> 16;
    status.st_nlink = 1;
    status.st_size = std::max<int64_t>(size, 0);
    status.st_atim = status.st_mtim = status.st_ctim = { modified ?: 1767225600, 0 };
    return size == -1 ? settingErrno(ENOENT) : 0;
}

std::optional<Vector<std::pair<CString, bool>>> EmbeddedFile::list()
{
    Vector<std::pair<CString, bool>> result;
    TRY(isDirectory() || !settingErrno(size < 0 ? ENOENT : ENOTDIR));
    embedder.listDirectory(path.data(), path.size(), &result, [](void* list, const char* name, size_t size, bool isDirectory) { static_cast<decltype(result)*>(list)->append({ std::string_view(name, size), isDirectory }); });
    for (auto& entry : result) {
        if (entry.first.view().ends_with(".in") && namesPrefix(path))
            entry.first = entry.first.view().substr(0, entry.first.length() - 3);
    }
    return result;
}

std::optional<int> openFile(int directory, const char* path, int flags, int mode)
{
    if (mountOf(path) ? (flags & O_ACCMODE) != O_RDONLY || EmbeddedFile(path).isDirectory() : isInExecutable(path) && EmbeddedFile(path).isDirectory()) [[unlikely]]
        return retryingCall([&] { return openat(directory, realFile(path).c_str(), flags, mode); });
    return retryingCall([&] { return isEmbedded(path) ? EmbeddedFile(path).open(flags) : openat(directory, path, flags, mode); });
}
static int changeFlag(int file, int get, int set, int flag, bool isSet)
{
    int flags = fcntl(file, get);
    return flags < 0 || !!(flags & flag) == isSet ? flags : fcntl(file, set, flags ^ flag);
}
bool setInheritable(int file, bool isInheritable) { return changeFlag(file, F_GETFD, F_SETFD, FD_CLOEXEC, !isInheritable) >= 0 || osError(); }
bool setBlocking(int file, bool isBlocking) { return changeFlag(file, F_GETFL, F_SETFL, O_NONBLOCK, !isBlocking) >= 0 || osError(); }
bool fillRandom(std::span<uint8_t> buffer)
{
    for (size_t i = 0; i < buffer.size(); i += 256)
        TRY(getentropy(buffer.data() + i, std::min<size_t>(buffer.size() - i, 256)) >= 0 || osError());
    return true;
}
static void closeRange(int first, int last)
{
    TRY_VOID(first <= last);
#if OS(LINUX)
    if (!syscall(436, first, last, 0))
        return;
#elif OS(FREEBSD)
    if (!close_range(first, last, 0))
        return;
#endif
    for (int limit = std::min<long>(last, sysconf(_SC_OPEN_MAX)); first <= limit; ++first)
        close(first);
}

PY_MACROS(addPosixConstants, F_OK, R_OK, W_OK, X_OK, NGROUPS_MAX, TMP_MAX, WCONTINUED, WNOHANG, WUNTRACED, O_RDONLY, O_WRONLY, O_RDWR, O_NDELAY, O_NONBLOCK, O_APPEND, O_DSYNC, O_RSYNC, O_SYNC, O_NOCTTY,
    O_CREAT, O_EXCL, O_TRUNC, O_XATTR, O_LARGEFILE, O_SHLOCK, O_EXLOCK, O_EXEC, O_SEARCH, O_PATH, O_TTY_INIT, O_TMPFILE, PRIO_PROCESS, PRIO_PGRP, PRIO_USER, PRIO_DARWIN_THREAD, PRIO_DARWIN_PROCESS, PRIO_DARWIN_BG,
    PRIO_DARWIN_NONUI, O_CLOEXEC, O_ACCMODE, O_EVTONLY, O_FSYNC, O_SYMLINK, SEEK_HOLE, SEEK_DATA, O_ASYNC, O_DIRECT, O_DIRECTORY, O_NOFOLLOW, O_NOFOLLOW_ANY, O_NOATIME, EX_OK, EX_USAGE, EX_DATAERR, EX_NOINPUT,
    EX_NOUSER, EX_NOHOST, EX_UNAVAILABLE, EX_SOFTWARE, EX_OSERR, EX_OSFILE, EX_CANTCREAT, EX_IOERR, EX_TEMPFAIL, EX_PROTOCOL, EX_NOPERM, EX_CONFIG, EX_NOTFOUND, ST_RDONLY, ST_NOSUID, ST_NODEV, ST_NOEXEC,
    ST_SYNCHRONOUS, ST_MANDLOCK, ST_WRITE, ST_APPEND, ST_NOATIME, ST_NODIRATIME, ST_RELATIME, TFD_NONBLOCK, TFD_CLOEXEC, TFD_TIMER_ABSTIME, TFD_TIMER_CANCEL_ON_SET, POSIX_FADV_NORMAL, POSIX_FADV_SEQUENTIAL,
    POSIX_FADV_RANDOM, POSIX_FADV_NOREUSE, POSIX_FADV_WILLNEED, POSIX_FADV_DONTNEED, PIDFD_NONBLOCK, WEXITED, WNOWAIT, WSTOPPED, CLD_EXITED, CLD_KILLED, CLD_DUMPED, CLD_TRAPPED, CLD_STOPPED, CLD_CONTINUED,
    F_LOCK, F_TLOCK, F_ULOCK, F_TEST, SPLICE_F_MOVE, SPLICE_F_NONBLOCK, SPLICE_F_MORE, SCHED_OTHER, SCHED_DEADLINE, SCHED_FIFO, SCHED_NORMAL, SCHED_RR, SCHED_BATCH, SCHED_IDLE, SCHED_RESET_ON_FORK, CLONE_FS, CLONE_FILES, CLONE_NEWNS,
    CLONE_NEWCGROUP, CLONE_NEWUTS, CLONE_NEWIPC, CLONE_NEWUSER, CLONE_NEWPID, CLONE_NEWNET, CLONE_NEWTIME, CLONE_SYSVSEM, CLONE_THREAD, CLONE_SIGHAND, CLONE_VM, XATTR_CREATE, XATTR_REPLACE, XATTR_SIZE_MAX,
    RTLD_LAZY, RTLD_NOW, RTLD_GLOBAL, RTLD_LOCAL, RTLD_NODELETE, RTLD_NOLOAD, RTLD_DEEPBIND, RTLD_MEMBER, GRND_RANDOM, GRND_NONBLOCK, MFD_CLOEXEC, MFD_ALLOW_SEALING, MFD_HUGETLB, MFD_HUGE_SHIFT, MFD_HUGE_MASK,
    MFD_HUGE_64KB, MFD_HUGE_512KB, MFD_HUGE_1MB, MFD_HUGE_2MB, MFD_HUGE_8MB, MFD_HUGE_16MB, MFD_HUGE_32MB, MFD_HUGE_256MB, MFD_HUGE_512MB, MFD_HUGE_1GB, MFD_HUGE_2GB, MFD_HUGE_16GB, EFD_CLOEXEC, EFD_NONBLOCK,
    EFD_SEMAPHORE, AT_NO_AUTOMOUNT, STATX_TYPE, STATX_MODE, STATX_NLINK, STATX_UID, STATX_GID, STATX_ATIME, STATX_MTIME, STATX_CTIME, STATX_INO, STATX_SIZE, STATX_BLOCKS, STATX_BASIC_STATS, STATX_BTIME,
    STATX_MNT_ID, STATX_DIOALIGN, STATX_MNT_ID_UNIQUE, STATX_SUBVOL, STATX_WRITE_ATOMIC, STATX_DIO_READ_ALIGN, AT_STATX_SYNC_AS_STAT, AT_STATX_FORCE_SYNC, AT_STATX_DONT_SYNC, NODEV, SF_NODISKIO, SF_MNOWAIT, SF_SYNC,
    SF_NOCACHE)
PY_MACROS(addPathConfigurationNames, _PC_ASYNC_IO, _PC_CHOWN_RESTRICTED, _PC_FILESIZEBITS, _PC_LINK_MAX, _PC_MAX_CANON, _PC_MAX_INPUT, _PC_NAME_MAX, _PC_NO_TRUNC, _PC_PATH_MAX, _PC_PIPE_BUF, _PC_PRIO_IO,
    _PC_SOCK_MAXBUF, _PC_SYNC_IO, _PC_VDISABLE, _PC_MIN_HOLE_SIZE, _PC_ALLOC_SIZE_MIN, _PC_REC_INCR_XFER_SIZE, _PC_REC_MAX_XFER_SIZE, _PC_REC_MIN_XFER_SIZE, _PC_REC_XFER_ALIGN, _PC_SYMLINK_MAX, _PC_XATTR_ENABLED, _PC_XATTR_EXISTS)
PY_MACROS(addStringConfigurationNames, _CS_GNU_LIBC_VERSION, _CS_GNU_LIBPTHREAD_VERSION, _CS_LFS64_CFLAGS, _CS_LFS64_LDFLAGS, _CS_LFS64_LIBS, _CS_LFS64_LINTFLAGS, _CS_LFS_CFLAGS, _CS_LFS_LDFLAGS, _CS_LFS_LIBS,
    _CS_LFS_LINTFLAGS, _CS_PATH, _CS_XBS5_ILP32_OFF32_CFLAGS, _CS_XBS5_ILP32_OFF32_LDFLAGS, _CS_XBS5_ILP32_OFF32_LIBS, _CS_XBS5_ILP32_OFF32_LINTFLAGS, _CS_XBS5_ILP32_OFFBIG_CFLAGS,
    _CS_XBS5_ILP32_OFFBIG_LDFLAGS, _CS_XBS5_ILP32_OFFBIG_LIBS, _CS_XBS5_ILP32_OFFBIG_LINTFLAGS, _CS_XBS5_LP64_OFF64_CFLAGS, _CS_XBS5_LP64_OFF64_LDFLAGS, _CS_XBS5_LP64_OFF64_LIBS, _CS_XBS5_LP64_OFF64_LINTFLAGS,
    _CS_XBS5_LPBIG_OFFBIG_CFLAGS, _CS_XBS5_LPBIG_OFFBIG_LDFLAGS, _CS_XBS5_LPBIG_OFFBIG_LIBS, _CS_XBS5_LPBIG_OFFBIG_LINTFLAGS)
PY_MACROS(addSystemConfigurationNames, _SC_2_CHAR_TERM, _SC_2_C_BIND, _SC_2_C_DEV, _SC_2_C_VERSION, _SC_2_FORT_DEV, _SC_2_FORT_RUN, _SC_2_LOCALEDEF, _SC_2_SW_DEV, _SC_2_UPE, _SC_2_VERSION, _SC_AIO_LISTIO_MAX,
    _SC_AIO_MAX, _SC_AIO_PRIO_DELTA_MAX, _SC_ARG_MAX, _SC_ASYNCHRONOUS_IO, _SC_ATEXIT_MAX, _SC_AVPHYS_PAGES, _SC_BC_BASE_MAX, _SC_BC_DIM_MAX, _SC_BC_SCALE_MAX, _SC_BC_STRING_MAX, _SC_CHARCLASS_NAME_MAX,
    _SC_CHAR_BIT, _SC_CHAR_MAX, _SC_CHAR_MIN, _SC_CHILD_MAX, _SC_CLK_TCK, _SC_COLL_WEIGHTS_MAX, _SC_DELAYTIMER_MAX, _SC_EQUIV_CLASS_MAX, _SC_EXPR_NEST_MAX, _SC_FSYNC, _SC_GETGR_R_SIZE_MAX, _SC_GETPW_R_SIZE_MAX,
    _SC_INT_MAX, _SC_INT_MIN, _SC_IOV_MAX, _SC_JOB_CONTROL, _SC_LINE_MAX, _SC_LOGIN_NAME_MAX, _SC_LONG_BIT, _SC_MAPPED_FILES, _SC_MB_LEN_MAX, _SC_MEMLOCK, _SC_MEMLOCK_RANGE, _SC_MEMORY_PROTECTION,
    _SC_MESSAGE_PASSING, _SC_MQ_OPEN_MAX, _SC_MQ_PRIO_MAX, _SC_NGROUPS_MAX, _SC_NL_ARGMAX, _SC_NL_LANGMAX, _SC_NL_MSGMAX, _SC_NL_NMAX, _SC_NL_SETMAX, _SC_NL_TEXTMAX, _SC_NPROCESSORS_CONF, _SC_NPROCESSORS_ONLN,
    _SC_NZERO, _SC_OPEN_MAX, _SC_PAGESIZE, _SC_PAGE_SIZE, _SC_PASS_MAX, _SC_PHYS_PAGES, _SC_PII, _SC_PII_INTERNET, _SC_PII_INTERNET_DGRAM, _SC_PII_INTERNET_STREAM, _SC_PII_OSI, _SC_PII_OSI_CLTS,
    _SC_PII_OSI_COTS, _SC_PII_OSI_M, _SC_PII_SOCKET, _SC_PII_XTI, _SC_POLL, _SC_PRIORITIZED_IO, _SC_PRIORITY_SCHEDULING, _SC_REALTIME_SIGNALS, _SC_RE_DUP_MAX, _SC_RTSIG_MAX, _SC_SAVED_IDS, _SC_SCHAR_MAX,
    _SC_SCHAR_MIN, _SC_SELECT, _SC_SEMAPHORES, _SC_SEM_NSEMS_MAX, _SC_SEM_VALUE_MAX, _SC_SHARED_MEMORY_OBJECTS, _SC_SHRT_MAX, _SC_SHRT_MIN, _SC_SIGQUEUE_MAX, _SC_SSIZE_MAX, _SC_STREAM_MAX, _SC_SYNCHRONIZED_IO,
    _SC_THREADS, _SC_THREAD_ATTR_STACKADDR, _SC_THREAD_ATTR_STACKSIZE, _SC_THREAD_DESTRUCTOR_ITERATIONS, _SC_THREAD_KEYS_MAX, _SC_THREAD_PRIORITY_SCHEDULING, _SC_THREAD_PRIO_INHERIT, _SC_THREAD_PRIO_PROTECT,
    _SC_THREAD_PROCESS_SHARED, _SC_THREAD_SAFE_FUNCTIONS, _SC_THREAD_STACK_MIN, _SC_THREAD_THREADS_MAX, _SC_TIMERS, _SC_TIMER_MAX, _SC_TTY_NAME_MAX, _SC_TZNAME_MAX, _SC_T_IOV_MAX, _SC_UCHAR_MAX, _SC_UINT_MAX,
    _SC_UIO_MAXIOV, _SC_ULONG_MAX, _SC_USHRT_MAX, _SC_VERSION, _SC_WORD_BIT, _SC_XBS5_ILP32_OFF32, _SC_XBS5_ILP32_OFFBIG, _SC_XBS5_LP64_OFF64, _SC_XBS5_LPBIG_OFFBIG, _SC_XOPEN_CRYPT, _SC_XOPEN_ENH_I18N,
    _SC_XOPEN_LEGACY, _SC_XOPEN_REALTIME, _SC_XOPEN_REALTIME_THREADS, _SC_XOPEN_SHM, _SC_XOPEN_UNIX, _SC_XOPEN_VERSION, _SC_XOPEN_XCU_VERSION, _SC_XOPEN_XPG2, _SC_XOPEN_XPG3, _SC_XOPEN_XPG4, _SC_MINSIGSTKSZ)
#if OS(LINUX)
PY_STRUCT(stat_result, "os.stat_result", st_mode, st_ino, st_dev, st_nlink, st_uid, st_gid, st_size, _, _, _, st_atime, st_mtime, st_ctime, st_atime_ns, st_mtime_ns, st_ctime_ns, st_blksize, st_blocks, st_rdev)
#else
PY_STRUCT(bsd_stat_result, "os.stat_result", st_mode, st_ino, st_dev, st_nlink, st_uid, st_gid, st_size, _, _, _, st_atime, st_mtime, st_ctime, st_atime_ns, st_mtime_ns, st_ctime_ns, st_blksize, st_blocks, st_rdev, st_flags, st_gen, st_birthtime)
#define stat_result_spec bsd_stat_result_spec
#endif
PY_STRUCT(statvfs_result, "os.statvfs_result", f_bsize, f_frsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_favail, f_flag, f_namemax, f_fsid)
PY_STRUCT(terminal_size, "os.terminal_size", columns, lines)
PY_STRUCT(sched_param, "posix.sched_param", sched_priority)
PY_STRUCT(times_result, "posix.times_result", user, system, children_user, children_system, elapsed)
PY_STRUCT(uname_result, "posix.uname_result", sysname, nodename, release, version, machine)
PY_STRUCT(waitid_result, "posix.waitid_result", si_pid, si_uid, si_signo, si_status, si_code)
PY_STRUCT(struct_rusage, "resource.struct_rusage", ru_utime, ru_stime, ru_maxrss, ru_ixrss, ru_idrss, ru_isrss, ru_minflt, ru_majflt, ru_nswap, ru_inblock, ru_oublock, ru_msgsnd, ru_msgrcv, ru_nsignals, ru_nvcsw, ru_nivcsw)
PY_TYPE(DirEntry, "posix.DirEntry", PyDirEntry, object)
PY_TYPE(ScandirIterator, "posix.ScandirIterator", PyScandirIterator, object)
#if OS(LINUX)
PY_TYPE(statx_result, "os.statx_result", PyStatxResult, object)
#endif

DEF(posix, _create_environ)()
{
    PyDict* result = newDict();
    StringArray given { variablesToStartWith ? *variablesToStartWith : Vector<CString> { } };
    for (char** variable = variablesToStartWith ? given.data() : environ; variable && *variable; ++variable) {
        if (const char* equals = **variable ? strchr(*variable + 1, '=') : nullptr)
            result->setDefault(newBytes(std::string_view(*variable, equals)), newBytes(equals + 1));
    }
    return result;
}
static auto closeFromAction() { return reinterpret_cast<decltype(&posix_spawn_file_actions_addclose)>(dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addclosefrom_np")); }
#if OS(DARWIN)
#define UNLESS_DARWIN(text)
#else
#define UNLESS_DARWIN(text) text
#endif
PY_MODULE(posix, "posix")(PyModule* module)
{
    addPosixConstants(module->dict);
    if (closeFromAction())
        module->add("POSIX_SPAWN_CLOSEFROM", 3);
    ADD_CONSTANTS(module, P_PID, P_PGID, P_ALL);
    addConstants(module, "POSIX_SPAWN_OPEN,POSIX_SPAWN_CLOSE,POSIX_SPAWN_DUP2", { 0, 1, 2 });
#if OS(LINUX)
    addConstants(module, "P_PIDFD,PIDFD_NONBLOCK,RWF_HIPRI,RWF_DSYNC,RWF_SYNC,RWF_NOWAIT,RWF_APPEND", { 3, O_NONBLOCK, 1, 2, 4, 8, 16 });
    module->add(TYPE(statx_result));
#endif
#if OS(DARWIN)
    addConstants(module, "_COPYFILE_DATA,_COPYFILE_STAT,_COPYFILE_ACL,_COPYFILE_XATTR", { COPYFILE_DATA, COPYFILE_STAT, COPYFILE_ACL, COPYFILE_XATTR });
#else
    module->add(TYPE(sched_param));
#endif
    for (PyType* type : { TYPE(waitid_result), TYPE(stat_result), TYPE(statvfs_result), TYPE(terminal_size), TYPE(DirEntry), TYPE(times_result), TYPE(uname_result) })
        module->add(type);
    return module->add("environ", sharedVariables() ?: posix__create_environ()) && module->add("pathconf_names", addPathConfigurationNames(newDict())) && module->add("confstr_names", addStringConfigurationNames(newDict()))
        && module->add("sysconf_names", addSystemConfigurationNames(newDict())) && module->add("error", ty().OSError) && module->add("_have_functions", split(newStr(
            UNLESS_DARWIN("HAVE_EVENTFD HAVE_TIMERFD_CREATE ") "HAVE_FACCESSAT HAVE_FCHDIR HAVE_FCHMOD HAVE_FCHMODAT HAVE_FCHOWN HAVE_FCHOWNAT " UNLESS_DARWIN("HAVE_FEXECVE ") "HAVE_FDOPENDIR HAVE_FPATHCONF HAVE_FSTATAT HAVE_FSTATVFS HAVE_FTRUNCATE "
            "HAVE_FUTIMENS HAVE_FUTIMES " UNLESS_DARWIN("HAVE_FUTIMESAT ") "HAVE_LINKAT "
#if !OS(LINUX)
            "HAVE_LCHFLAGS HAVE_LCHMOD "
#endif
            "HAVE_LCHOWN HAVE_LSTAT HAVE_LUTIMES " UNLESS_DARWIN("HAVE_MEMFD_CREATE ") "HAVE_MKDIRAT HAVE_MKFIFOAT HAVE_MKNODAT HAVE_OPENAT HAVE_READLINKAT HAVE_RENAMEAT HAVE_SYMLINKAT HAVE_UNLINKAT HAVE_UTIMENSAT HAVE_PTSNAME_R"), nullptr));
}

// Files and directories

NEW(stat_result)(PyType* type, const Args& args)
{
    PyTuple* result = asTuple(TRY(structSequenceNew(type, args)));
    for (int i = 7; i < 10; ++i)
        result->set(i + 3, unlessNone(result->at(i + 3)) ?: result->at(i));
    return result;
}
SHARE(bsd_stat_result, stat_result, __new__)
static JSValue inSeconds(const auto& time) { return pyFloat(time.tv_sec + 1e-9 * time.tv_nsec); }
static JSValue inNanoseconds(const auto& time) { return pyIntSlow(static_cast<Int128>(time.tv_sec) * 1'000'000'000 + time.tv_nsec); }
static JSValue statOf(const Path& path, int directory, bool follows)
{
    struct stat s;
    if (BLOCKING(path.isFd ? fstat(path.fd, &s) : isEmbedded(path.chars()) ? EmbeddedFile(path.chars()).stat(s) : fstatat(directory, path.chars(), &s, noFollow(follows || isCommand(path.chars())))))
        return noneOrError(-1, path);
    return newStructSequence(TYPE(stat_result), { pyInt(s.st_mode), pyInt(s.st_ino), deviceObject(s.st_dev), pyInt(s.st_nlink), idObject(s.st_uid), idObject(s.st_gid), pyInt(s.st_size), pyInt(s.st_atim.tv_sec),
        pyInt(s.st_mtim.tv_sec), pyInt(s.st_ctim.tv_sec), inSeconds(s.st_atim), inSeconds(s.st_mtim), inSeconds(s.st_ctim), inNanoseconds(s.st_atim), inNanoseconds(s.st_mtim), inNanoseconds(s.st_ctim),
        pyInt(s.st_blksize), pyInt(s.st_blocks), deviceObject(s.st_rdev),
#if !OS(LINUX)
        pyInt(s.st_flags), pyInt(s.st_gen), inSeconds(s.st_birthtim)
#endif
    });
}
DEF(posix, stat)(const PathOrFd& path, DirFd directory, bool follows) { return checkCombination("stat", path, directory, follows) ? statOf(path, directory, follows) : JSValue(); }
DEF(posix, lstat)(const Path& path, DirFd directory) { return statOf(path, directory, false); }
DEF(posix, fstat)(int fd) { return statOf({ .fd = fd, .isFd = true }, AT_FDCWD, true); }
DEF(posix, access)(const Path& path, int mode, DirFd directory, bool usesEffectiveIds, bool follows)
{
    struct stat status;
    return pyBool(isEmbedded(path.chars()) ? !EmbeddedFile(path.chars()).stat(status) && !(mode & ~status.st_mode) : !BLOCKING(faccessat(directory, path.chars(), mode, noFollow(follows) | (usesEffectiveIds ? AT_EACCESS : 0))));
}
static int reportingDirectory(int result) { return result || (embedder.didChangeDirectory(rt().ownsVM ? nullptr : global()), false) ? -1 : 0; }
DEF(posix, chdir)(const PathOrFd& path) { return AUDIT("os.chdir", path.object) ? noneOrError(reportingDirectory(path.isFd ? fchdir(path.fd) : chdir(path.real().c_str())), path) : JSValue(); }
DEF(posix, fchdir)(FileDescriptor fd) { return AUDIT("os.chdir", pyInt(+fd)) ? noneOrError(reportingDirectory(fchdir(fd))) : JSValue(); }
DEF(posix, chmod)(const PathOrFd& path, int mode, DirFd directory, bool follows = true)
{
    TRY(AUDIT("os.chmod", path.object, pyInt(mode), directory));
    if (int result = BLOCKING(path.isFd ? fchmod(path.fd, mode) : fchmodat(directory, path, mode, noFollow(follows))); !result || follows || errno != ENOTSUP)
        return noneOrError(result, path);
    return directory != AT_FDCWD ? valueError("chmod: cannot use dir_fd and follow_symlinks together") : notImplementedError("chmod: follow_symlinks unavailable on this platform");
}
DEF(posix, fchmod)(int fd, int mode) { return AUDIT("os.chmod", pyInt(fd), pyInt(mode), pyInt(-1)) ? noneOrError(BLOCKING(fchmod(fd, mode))) : JSValue(); }
DEF(posix, chown)(const PathOrFd& path, Uid user, Gid group, DirFd directory, bool follows)
{
    TRY(path.isFd && directory != AT_FDCWD ? valueError("chown: can't specify both dir_fd and fd") : checkCombination("chown", path, directory, follows));
    TRY(AUDIT("os.chown", path.object, pyInt(+user), pyInt(+group), directory));
    return noneOrError(BLOCKING(path.isFd ? fchown(path.fd, user, group) : fchownat(directory, path, user, group, noFollow(follows))), path);
}
DEF(posix, fchown)(int fd, Uid user, Gid group) { return AUDIT("os.chown", pyInt(fd), pyInt(+user), pyInt(+group), pyInt(-1)) ? noneOrError(BLOCKING(fchown(fd, user, group))) : JSValue(); }
DEF(posix, lchown)(const Path& path, Uid user, Gid group) { return posix_chown({ path }, user, group, { }, false); }
DEF(posix, chroot)(const Path& path) { return noneOrError(reportingDirectory(chroot(path)), path); }
static JSValue currentDirectory(const Path& kind)
{
    std::string directory(1024, 0);
    while (!getcwd(directory.data(), directory.size())) {
        TRY(errno == ERANGE || osError());
        directory.resize(directory.size() * 2);
    }
    return kind.wrap(directory.c_str());
}
DEF(posix, getcwd)() { return currentDirectory({ }); }
DEF(posix, getcwdb)() { return currentDirectory({ emptyBytes() }); }
DEF(posix, link)(const Path& from, const Path& to, DirFd fromDirectory, DirFd toDirectory, bool follows = true)
{
    return AUDIT("os.link", from.object, to.object, fromDirectory, toDirectory) ? noneOrError(BLOCKING(linkat(fromDirectory, from.real().c_str(), toDirectory, to, follows ? AT_SYMLINK_FOLLOW : 0)), from, to) : JSValue();
}
DEF(posix, rename)(const Path& from, const Path& to, DirFd fromDirectory, DirFd toDirectory)
{
    return AUDIT("os.rename", from.object, to.object, fromDirectory, toDirectory) ? noneOrError(BLOCKING(renameat(fromDirectory, from, toDirectory, to)), from, to) : JSValue();
}
ALIAS(posix, replace, posix, rename)
DEF(posix, symlink)(const Path& from, const Path& to, bool, DirFd directory) { return AUDIT("os.symlink", from.object, to.object, directory) ? noneOrError(BLOCKING(symlinkat(from.real().c_str(), directory, to)), from, to) : JSValue(); }
DEF(posix, mkdir)(const Path& path, int mode, DirFd directory) { return AUDIT("os.mkdir", path.object, pyInt(mode), directory) ? noneOrError(isEmbedded(path) ? settingErrno(EmbeddedFile(path).size == -1 ? EROFS : EEXIST) : BLOCKING(mkdirat(directory, path, mode)), path) : JSValue(); }
DEF(posix, rmdir)(const Path& path, DirFd directory) { return AUDIT("os.rmdir", path.object, directory) ? noneOrError(BLOCKING(unlinkat(directory, path, AT_REMOVEDIR)), path) : JSValue(); }
DEF(posix, unlink)(const Path& path, DirFd directory) { return AUDIT("os.remove", path.object, directory) ? noneOrError(BLOCKING(unlinkat(directory, path, 0)), path) : JSValue(); }
ALIAS(posix, remove, posix, unlink)
DEF(posix, readlink)(const Path& path, DirFd directory)
{
    char buffer[PATH_MAX];
    ssize length = isCommand(path.chars()) || (isEmbedded(path.chars()) && EmbeddedFile(path.chars()).size != -1) ? settingErrno(EINVAL) : BLOCKING(readlinkat(directory, path, buffer, sizeof(buffer)));
    return length < 0 ? osError(path.object) : path.wrap(std::string_view(buffer, length));
}
DEF(posix, mkfifo)(const Path& path, int mode, DirFd directory) { return noneOrError(BLOCKING(mkfifoat(directory, path, mode))); }
DEF(posix, mknod)(const Path& path, int mode, Device device, DirFd directory) { return noneOrError(BLOCKING(mknodat(directory, path, mode, device))); }
DEF(posix, major)(Device device) { return idObject(major(device.value)); }
DEF(posix, minor)(Device device) { return idObject(minor(device.value)); }
DEF(posix, makedev)(Device high, Device low) { return std::max<uint64_t>(high + 1, low + 1) > 1ULL << 32 ? overflowError("Python int too large to convert to C unsigned int") : deviceObject(makedev(high.value, low.value)); }
DEF(posix, umask)(int mask) { return pyInt(umask(mask)); }
DEF(posix, utime)(const PathOrFd& path, JSValue seconds, JSValue nanoseconds, DirFd directory, bool follows)
{
    if (!isNone(seconds) && nanoseconds)
        return valueError("utime: you may specify either 'times' or 'ns' but not both");
    JSValue given = nanoseconds ?: unlessNone(seconds);
    if (given && (!isExactTuple(given) || asTuple(given)->size() != 2))
        return typeError(nanoseconds ? "utime: 'ns' must be a tuple of two ints" : "utime: 'times' must be either a tuple of two numbers or None");
    timespec times[2];
    for (int i = 0, mark = pool.size; given && i < 2; ++i, drainPool(mark)) {
        JSValue item = asTuple(given)->at(i);
        JSValue parts = nanoseconds ? TRY(divmod(item, pyInt(1'000'000'000))) : given;
        if (!isTuple(parts) || asTuple(parts)->size() != 2)
            return typeError("%.200s.__divmod__() must return a 2-tuple, not %.200s", typeOf(item)->shortName(), typeOf(parts)->shortName());
        std::tie(times[i].tv_sec, times[i].tv_nsec) = nanoseconds ? std::pair<int64_t, long> { TRY(toTimeT(TRY(toIndex(asTuple(parts)->at(0))))), TRY(toInt64(asTuple(parts)->at(1))) } : TRY(splitTime(item, 1'000'000'000, Round::Floor));
    }
    TRY(checkCombination("utime", path, directory, follows) && AUDIT("os.utime", path.object, seconds, orNone(nanoseconds), directory));
    return noneOrError(BLOCKING(path.isFd ? futimens(path.fd, given ? times : nullptr) : utimensat(directory, path, given ? times : nullptr, noFollow(follows))), path);
}
DEF(posix, ftruncate)(int fd, long length) { return AUDIT("os.truncate", pyInt(fd), pyInt(length)) ? noneOrError(BLOCKING(ftruncate(fd, length))) : JSValue(); }
DEF(posix, truncate)(const PathOrFd& path, long length) { return path.isFd ? posix_ftruncate(path.fd, length) : AUDIT("os.truncate", path.object, pyInt(length)) ? noneOrError(BLOCKING(truncate(path, length)), path) : JSValue(); }
DEF(posix, statvfs)(const PathOrFd& path)
{
#if OS(DARWIN)
    struct statfs s; // The other has 32 bits for the counts.
    if (BLOCKING(path.isFd ? fstatfs(path.fd, &s) : statfs(path.real().c_str(), &s)))
        return noneOrError(-1, path);
    return newStructSequence(TYPE(statvfs_result), { pyInt(s.f_iosize), pyInt(s.f_bsize), pyInt(s.f_blocks), pyInt(s.f_bfree), pyInt(s.f_bavail), pyInt(s.f_files), pyInt(s.f_ffree), pyInt(s.f_ffree),
        pyInt((s.f_flags & MNT_RDONLY ? ST_RDONLY : 0) | (s.f_flags & MNT_NOSUID ? ST_NOSUID : 0)), pyInt(NAME_MAX), pyInt(static_cast<uint64_t>(s.f_fsid.val[0])) });
#else
    struct statvfs s;
    if (BLOCKING(path.isFd ? fstatvfs(path.fd, &s) : statvfs(path.real().c_str(), &s)))
        return noneOrError(-1, path);
    return newStructSequence(TYPE(statvfs_result), { pyInt(s.f_bsize), pyInt(s.f_frsize), pyInt(s.f_blocks), pyInt(s.f_bfree), pyInt(s.f_bavail), pyInt(s.f_files), pyInt(s.f_ffree), pyInt(s.f_favail), pyInt(s.f_flag),
        pyInt(s.f_namemax), pyInt(s.f_fsid) });
#endif
}
DEF(posix, fstatvfs)(int fd) { return posix_statvfs({ { .fd = fd, .isFd = true } }); }
DEF(posix, fspath)(JSValue path) { return fsPath(path); }
static size_t rootLength(std::string_view path) { return path.starts_with('/') + (path.starts_with("//") && !path.starts_with("///")); }
DEF(posix, _path_splitroot_ex)(const LexicalPath& path)
{
    std::string_view text = textOf(path.bytes->span());
    return tupleOf(path.wrap(""), path.wrap(text.substr(0, rootLength(text))), path.wrap(text.substr(rootLength(text))));
}
DEF(posix, _path_normpath)(const LexicalPath& path) { return path.wrap(normalizedPath(textOf(path.bytes->span()))); }

struct Directory {
    ~Directory() { close(); }
    bool open(const Path& path)
    {
        TRY(!isEmbedded(path.chars()) || (embedded = EmbeddedFile(path.chars()).list()) || osError(path.object));
        int file = embedded && !mountOf(path.chars()) ? -1 : TRY(retryingCall([&] { return (isShared = path.isFd) ? fcntl(path.fd, F_DUPFD_CLOEXEC, 0) : ::open(path.chars(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK); }));
        if ((file >= 0 && (stream = fdopendir(file))) || embedded)
            return true;
        noneOrError(-1, file < 0 && path.isFd ? Path { } : path);
        return file >= 0 && ::close(file) > 0;
    }
    bool close()
    {
        if (stream && isShared)
            rewinddir(stream);
        bool wasEmbedded = !!std::exchange(embedded, std::nullopt);
        return (stream && !closedir(std::exchange(stream, nullptr))) || wasEmbedded;
    }
    dirent* next() // Sets errno.
    {
        errno = 0;
        if (dirent* entry = stream ? readdir(stream) : nullptr; entry || !embedded || embedded->isEmpty()) {
            if (entry && embedded)
                embedded->removeFirstMatching([&](auto& other) { return other.first == entry->d_name; });
            return entry && (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) ? next() : entry;
        }
        embeddedEntry.d_type = embedded->last().second ? DT_DIR : DT_REG;
        strcpy(embeddedEntry.d_name, embedded->takeLast().first);
        return &embeddedEntry;
    }
    DIR* stream { nullptr };
    bool isShared { false };
    std::optional<Vector<std::pair<CString, bool>>> embedded;
    dirent embeddedEntry { };
};
DEF(posix, listdir)(const OptionalPath& path)
{
    Directory directory;
    TRY(AUDIT("os.listdir", path.object) && directory.open(path));
    PyList* result = newList();
    while (dirent* entry = directory.next())
        result->append(path.wrap(entry->d_name));
    return errno ? noneOrError(-1, path) : result;
}

struct PyDirEntry : PyObject {
    PY_CELL(PyDirEntry, PyObject)
    PY_FIELDS(JSValue, name, JSValue, path, JSValue, status, JSValue, linkStatus)
    JSValue stat(bool follows)
    {
        if (follows && TRY(is(S_IFLNK, false)))
            return status ?: (status = statOf({ path, TRY(fsConvert(path)) }, directory, true));
        return linkStatus ?: (linkStatus = statOf({ path, TRY(fsConvert(path)) }, directory, false));
    }
    Truth is(mode_t mode, bool follows)
    {
        if (kind != DT_UNKNOWN && !(follows && kind == DT_LNK))
            return mode >> 12 == kind;
        return (smallIntValue(asTuple(TRY_OR(return swallow(ty().FileNotFoundError) ? Truth(false) : std::nullopt, stat(follows)))->at(0)) & S_IFMT) == mode;
    }
    ino_t inode;
    int directory;
    uint8_t kind;
};
SLOT(DirEntry, tp_repr)(PyDirEntry* self) { return format("<DirEntry %R>", self->name); }
DEF(DirEntry, is_dir)(PyDirEntry* self, bool follows) { return pyBool(self->is(S_IFDIR, follows)); }
DEF(DirEntry, is_file)(PyDirEntry* self, bool follows) { return pyBool(self->is(S_IFREG, follows)); }
DEF(DirEntry, is_symlink)(PyDirEntry* self) { return pyBool(self->is(S_IFLNK, false)); }
DEF(DirEntry, is_junction)(JSValue) { return False; }
DEF(DirEntry, stat)(PyDirEntry* self, bool follows) { return self->stat(follows); }
DEF(DirEntry, inode)(PyDirEntry* self) { return pyInt(self->inode); }
DEF(DirEntry, __fspath__)(PyDirEntry* self) { return self->path; }
MEMBER(DirEntry, name, name)
MEMBER(DirEntry, path, path)

struct PyScandirIterator : PyObject {
    PY_CELL(PyScandirIterator, PyObject)
    PY_FIELDS(JSValue, path)
    Directory directory;
    std::string prefix;
    int fd;
};
SLOT(ScandirIterator, tp_iternext)(PyScandirIterator* self)
{
    dirent* entry = TRY_OR(return (noneOrError(-errno, { self->path }), self->directory.close(), JSValue()), self->directory.next());
    auto* result = make<PyDirEntry>(TYPE(DirEntry));
    result->name = Path { self->path }.wrap(entry->d_name);
    result->path = Path { self->path }.wrap(self->prefix + entry->d_name);
    result->inode = entry->d_ino;
    result->kind = entry->d_type;
    result->directory = self->fd;
    return result;
}
SLOT(ScandirIterator, tp_finalize)(PyScandirIterator* self)
{
    if (ErrorSaver saver; self->directory.close() && !warn(ty().ResourceWarning, format("unclosed scandir iterator %R", self), 1, self) && errorMatches(ty().Warning))
        reportUnraisable("Exception ignored while finalizing scandir iterator %R", self);
}
DEF(ScandirIterator, close)(PyScandirIterator* self) { return self->directory.close(), None; }
DEF(ScandirIterator, __enter__)(JSValue self) { return self; }
DEF(ScandirIterator, __exit__, "(*args, /)")(PyScandirIterator* self, const Args&) { return ScandirIterator_close(self); }
DEF(posix, scandir)(const OptionalPath& path)
{
    TRY(AUDIT("os.scandir", path.object));
    auto* self = make<PyScandirIterator>(TYPE(ScandirIterator));
    self->path = path.object;
    self->fd = path.isFd ? path.fd : AT_FDCWD;
    if (!path.isFd && !(self->prefix = path.chars()).ends_with('/'))
        self->prefix += '/';
    return self->directory.open(path) ? self : nullptr;
}

// Descriptors

DEF(posix, open)(const Path& path, int flags, int mode, DirFd directory)
{
    TRY(AUDIT("open", path.object, None, pyInt(flags | O_CLOEXEC)));
    int file = TRY(openFile(directory, path.chars(), flags | O_CLOEXEC, mode));
    return file < 0 ? osError(path.object) : pyInt(file);
}
// Programs close what they have not opened.
static int hiddenFile(int first, bool vacates = false) { return rt().usesEventLoop && !rt().ownsVM ? embedder.fileOfEventLoop(global(), first, vacates) : INT_MAX; }
DEF(posix, close)(int fd) { return noneOrError(fd == hiddenFile(fd) ? settingErrno(EBADF) : allowingThreads([&] { return close(fd); })); }
DEF(posix, closerange)(int first, int end)
{
    for (first = std::max(first, 0); first < end; ++first)
        closeRange(first, std::min(hiddenFile(first), end) - 1), first = std::min(hiddenFile(first), end - 1);
    return None;
}
DEF(posix, device_encoding)(int fd) { return !isatty(fd) ? None : rt().config.utf8Mode ? STR("utf-8") : localeEncoding(); }
DEF(posix, dup)(int fd) { return intOrError(TRY(retryingCall([&] { return fcntl(fd, F_DUPFD_CLOEXEC, 0); }))); }
DEF(posix, dup2)(int fd, int target, bool isInheritable) { return (fd == target && !isInheritable ? settingErrno(EINVAL) : hiddenFile(target, true) == target && target != INT_MAX ? settingErrno(EMFILE) : dup2(fd, target)) < 0 ? osError() : isInheritable || setInheritable(target, false) ? pyInt(target) : JSValue(); }
DEF(posix, lockf)(int fd, int command, long length) { return AUDIT("os.lockf", pyInt(fd), pyInt(command), pyInt(length)) ? noneOrError(allowingThreads([&] { return lockf(fd, command, length); })) : JSValue(); }
DEF(posix, lseek)(int fd, long position, int whence) { return intOrError(lseek(fd, position, whence)); }
DEF(posix, read)(int fd, ssize length) { return readWith(length, [&](void* buffer) { return read(fd, buffer, std::min<ssize>(length, INT_MAX)); }); }
DEF(posix, pread)(int fd, ssize length, long offset) { return readWith(length, [&](void* buffer) { return pread(fd, buffer, length, offset); }); }
DEF(posix, readinto)(int fd, WritableBuffer& buffer) { return intOrError(BLOCKING(read(fd, buffer.data, buffer.length))); }
DEF(posix, write)(int fd, Buffer& data) { return intOrError(BLOCKING(write(fd, data.data, std::min<ssize>(data.length, INT_MAX)))); }
DEF(posix, pwrite)(int fd, Buffer& data, long offset) { return intOrError(BLOCKING(pwrite(fd, data.data, data.length, offset))); }
static JSValue transferVector(const char* name, JSValue sequence, int flags, const auto& function)
{
    BufferList buffers;
    TRY(isSequence(sequence) || typeError("%s() arg 2 must be a sequence", name));
    for (ssize i = 0, count = TRY(sequenceLength(sequence)); i < count; ++i)
        TRY(buffers.append(TRY(sequenceItem(sequence, i)), flags));
    return intOrError(BLOCKING(function(buffers.vectors.span().data(), buffers.vectors.size())));
}
DEF(posix, readv)(int fd, JSValue buffers) { return transferVector("readv", buffers, PyBUF_WRITABLE, std::bind_front(readv, fd)); }
DEF(posix, writev)(int fd, JSValue buffers) { return transferVector("writev", buffers, PyBUF_SIMPLE, std::bind_front(writev, fd)); }
#if OS(LINUX)
#define POSITIONAL(function) [&](const iovec* vectors, int count) { return flags || offset == -1 ? syscall(SYS_##function##2, fd, vectors, count, offset, 0, flags) : function(fd, vectors, count, offset); }
#else
#define POSITIONAL(function) [&, _ = TRY(!flags || notImplementedError(#function "2: flags unavailable on this platform"))](const iovec* vectors, int count) { return function(fd, vectors, count, offset); }
#endif
DEF(posix, preadv)(int fd, JSValue buffers, long offset, int flags) { return transferVector("preadv2", buffers, PyBUF_WRITABLE, POSITIONAL(preadv)); }
DEF(posix, pwritev)(int fd, JSValue buffers, long offset, int flags) { return transferVector("pwritev", buffers, PyBUF_SIMPLE, POSITIONAL(pwritev)); }
DEF(posix, isatty)(int fd) { return pyBool(!!isatty(fd)); }
static JSValue pairOf(int result, int* files) { return result < 0 ? osError() : tupleOf(pyInt(files[0]), pyInt(files[1])); }
DEF(posix, pipe)()
{
    int files[2];
#if OS(DARWIN)
    return pairOf(pipe(files) ?: fcntl(files[0], F_SETFD, FD_CLOEXEC) ?: fcntl(files[1], F_SETFD, FD_CLOEXEC), files);
#else
    return pairOf(pipe2(files, O_CLOEXEC), files);
#endif
}
DEF(posix, fsync)(FileDescriptor fd) { return noneOrError(BLOCKING(fsync(fd))); }
DEF(posix, sync)() { return allowingThreads(sync), None; }
DEF(posix, get_inheritable)(int fd) { return pyBool(!(TRY(intOrError(fcntl(fd, F_GETFD))).asInt32() & FD_CLOEXEC)); }
DEF(posix, set_inheritable)(int fd, int isInheritable) { return noneIf(setInheritable(fd, isInheritable)); }
DEF(posix, get_blocking)(int fd) { return pyBool(!(TRY(intOrError(fcntl(fd, F_GETFL))).asInt32() & O_NONBLOCK)); }
DEF(posix, set_blocking)(int fd, bool isBlocking) { return noneIf(setBlocking(fd, isBlocking)); }

// Terminals

static JSValue nameFrom(const auto& function)
{
    char buffer[PATH_MAX];
    return [](int error) { return error > 0 ? errno = error : error; }(function(buffer, sizeof(buffer))) ? osError() : fsDecode(buffer);
}
DEF(posix, ttyname)(int fd) { return nameFrom(std::bind_front(ttyname_r, fd)); }
DEF(posix, ptsname)(FileDescriptor fd) { return nameFrom(std::bind_front(ptsname_r, fd)); }
DEF(posix, getlogin)() { return nameFrom(getlogin_r); }
DEF(posix, ctermid)() { return fsDecode(ctermid(nullptr)); }
DEF(posix, posix_openpt)(int flags)
{
    JSValue file = TRY(intOrError(posix_openpt(flags)));
    return setInheritable(file.asInt32(), false) ? file : JSValue();
}
DEF(posix, grantpt)(FileDescriptor fd) { return noneOrError(grantpt(fd)); }
DEF(posix, unlockpt)(FileDescriptor fd) { return noneOrError(unlockpt(fd)); }
DEF(posix, openpty)()
{
    int files[2] = { TRY(posix_posix_openpt(O_RDWR | O_NOCTTY)).asInt32() };
    return pairOf(grantpt(files[0]) ?: unlockpt(files[0]) ?: (files[1] = open(ptsname(files[0]), O_RDWR | O_NOCTTY | O_CLOEXEC)), files) ?: (close(files[0]), JSValue());
}
DEF(posix, login_tty)(FileDescriptor fd) { return setsid(), noneOrError(ioctl(fd, TIOCSCTTY, nullptr) ?: dup2(fd, 0) | dup2(fd, 1) | dup2(fd, 2) | (fd > 2 ? close(fd) : 0)); }
DEF(posix, tcgetpgrp)(int fd) { return intOrError(tcgetpgrp(fd)); }
DEF(posix, tcsetpgrp)(int fd, int group) { return noneOrError(tcsetpgrp(fd, group)); }
DEF(posix, get_terminal_size)(int fd = 1)
{
    winsize size;
    return ioctl(fd, TIOCGWINSZ, &size) ? osError() : newStructSequence(TYPE(terminal_size), { pyInt(size.ws_col), pyInt(size.ws_row) });
}
DEF(posix, _inputhook)() { return pyInt(TRY(runInputHook(0))); }
DEF(posix, _is_inputhook_installed)() { return pyBool(hasInputHook()); }

// Processes

static PyList* forkCallbacks(int kind) { return asList(asTuple(UNTIL(EndOfForkCallbacks, tupleOf(newList(), newList(), newList())))->at(kind)); }
static void runForkCallbacks(int kind)
{
    PoolScope poolScope;
    PyTuple* callbacks = forkCallbacks(kind)->toTuple();
    if (!kind)
        std::reverse(callbacks->data(), callbacks->data() + callbacks->size());
    for (JSValue callback : tidily(*callbacks)) {
        if (!call(callback))
            reportUnraisable("Exception ignored in atfork callback %R", callback);
    }
}
void willFork()
{
    runForkCallbacks(0);
    rt().importLock->lock(-1, Mutex::IgnoreSignals);
    engineWillFork();
    lockInterpreters();
}
void didFork(bool isChild)
{
    SetForScope preserveErrno(errno, 0);
    unlockInterpreters(isChild);
    engineDidFork(isChild);
    if (isChild) {
        threadsDidFork();
        signalsDidFork();
        namesDidFork();
        rt().runningLoop.clear(), rt().runningTask.clear();
    }
    rt().importLock->tryUnlock();
    runForkCallbacks(1 + isChild);
}
static pid_t forkInterpreter()
{
    willFork();
    pid_t pid = fork();
    didFork(!pid);
    return pid;
}
static JSValue forkAndWarn(const char* name)
{
    bool hasThreads = rt().threads.size() > 1 || hasForeignThreads() || (!rt().ownsVM && embedder.hasWorkers(global()));
    JSValue pid = TRY(intOrError(forkInterpreter()));
    return !pid.asInt32() || !hasThreads || deprecationWarning("This process (pid=%d) is multi-threaded, use of %s() may lead to deadlocks in the child.", getpid(), name) ? pid : JSValue();
}
static bool canFork() { return !rt().isFinalizing || raise(ty().PythonFinalizationError, "can't fork at interpreter shutdown"); }
static bool canExec() { return rt().config.allowsExec || runtimeError("exec not supported for isolated subinterpreters"); }
DEF(posix, fork)() { return canFork() && (rt().config.allowsFork || runtimeError("fork not supported for isolated subinterpreters")) && AUDIT("os.fork") ? forkAndWarn("fork") : JSValue(); }
DEF(posix, forkpty)()
{
    TRY(canFork() && (isMainInterpreter() || runtimeError("fork not supported for subinterpreters")) && AUDIT("os.forkpty"));
    PyTuple* files = asTuple(TRY(posix_openpty()));
    JSValue pid = TRY(forkAndWarn("forkpty"));
    close(files->at(!!pid.asInt32()).asInt32());
    return pid.asInt32() || posix_login_tty({ files->at(1).asInt32() }) ? tupleOf(pid, pid.asInt32() ? files->at(0) : pyInt(-1)) : nullptr;
}
DEF(posix, register_at_fork)(JSValue before, JSValue inChild, JSValue inParent)
{
    TRY(before || inChild || inParent || typeError("At least one argument is required."));
    for (auto [name, callback] : { std::pair { "before", before }, { "after_in_child", inChild }, { "after_in_parent", inParent } })
        TRY(!callback || isCallable(callback) || typeError("'%s' must be callable, not %s", name, typeOf(callback)->shortName()));
    return noneIf((!before || forkCallbacks(0)->append(before)) && (!inChild || forkCallbacks(2)->append(inChild)) && (!inParent || forkCallbacks(1)->append(inParent)));
}
DEF(posix, system)(EncodedPath command)
{
    StringArray variables, args { { "sh", "-c", "--", limitsForShell() + static_cast<const char*>(command) } };
    TRY(AUDIT("os.system", command.bytes) && variables.inheritEnvironment());
    return pyInt(allowingThreads([&] {
        if (variables.isLeftToLibrary)
            return system(args.strings[3]);
        int pid, status = 127 << 8;
        for (bool hasStarted = !posix_spawn(&pid, "/bin/sh", nullptr, nullptr, args.data(), variables.data()); hasStarted && waitpid(pid, &status, 0) < 0 && errno == EINTR;) { }
        return status;
    }));
}
DEF(posix, _exit)(int status) { _exit(status); }
DEF(posix, abort)() { signal(SIGABRT, SIG_DFL), abort(); }
DEF(posix, execv)(const Path& path, JSValue argv)
{
    StringArray args, variables;
    TRY(canExec() && args.appendArguments(argv, "execv() arg 2") && AUDIT("os.exec", path.object, argv, None) && variables.inheritEnvironment());
    return args.handTo(path), passLimitsOn(path), noneOrError(execve(path.real().c_str(), args.data(), variables.environment()));
}
DEF(posix, execve)(const PathOrFd& path, JSValue argv, JSValue environment)
{
    StringArray args, variables;
    TRY(canExec() && args.appendArguments(argv, "execve: argv", [&] { return isMapping(environment) || typeError("execve: environment must be a mapping object"); }) && variables.appendEnvironment(environment) && AUDIT("os.exec", path.object, argv, environment));
#if !OS(DARWIN)
    if (path.isFd)
        return passLimitsOn("/"), noneOrError(fexecve(path.fd, args.data(), variables.data()), path);
#endif
    return args.handTo(path), passLimitsOn(path), noneOrError(execve(path.real().c_str(), args.data(), variables.data()), path);
}
NEW(sched_param)(PyType* type, JSValue priority) { return newStructSequence(type, { priority }); }
DEF(sched_param, __reduce__)(PyTuple* self) { return tupleOf(typeOf(self), tupleOf(self->at(0))); }
struct Priority : sched_param { };
[[maybe_unused]] static bool convert(JSValue value, Priority& result, Parameter)
{
    int64_t priority = TRY(isExactly(value, TYPE(sched_param)) ? toInt64(asTuple(value)->at(0)) : typeError("must have a sched_param object"));
    return (result.sched_priority = priority) == priority || overflowError("sched_priority out of range");
}
static JSValue spawn(const char* name, decltype(posix_spawn) function, const Path& path, JSValue argv, JSValue environment, JSValue fileActions, JSValue givenGroup, bool resetsIds, bool startsSession,
    JSValue givenMask, JSValue givenDefaults, JSValue scheduler)
{
    StringArray args, variables;
    TRY(args.appendArguments(argv, (std::string(name) + ": argv").c_str(), [&] {
        return (isNone(environment) || isMapping(environment) || typeError("%s: environment must be a mapping object or None", name)) && (isNone(scheduler) || isTuple(scheduler) || typeError("%s: scheduler must be a tuple or None", name));
    }) && (isNone(environment) ? variables.inheritEnvironment() : variables.appendEnvironment(environment)));
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attributes);
    auto destroy = makeScopeExit([&] { posix_spawn_file_actions_destroy(&actions), posix_spawnattr_destroy(&attributes); });
    for (JSValue action : tidily(*TRY(toTuple(unlessNone(fileActions) ?: emptyTuple(), "file_actions must be a sequence or None")))) {
        int64_t kind = TRY(isTuple(action) && asTuple(action)->size() ? toInt64(asTuple(action)->at(0)) : typeError("Each file_actions element must be a non-empty tuple"));
        Values parts = asTuple(action)->span().subspan(1);
        auto [what, count] = TRY(isValidIndex(kind, 3 + !!closeFromAction()) || typeError("Unknown file_actions identifier")) && !kind ? std::pair { "open", 5 } : kind == 2 ? std::pair { "dup2", 3 } : std::pair { kind == 1 ? "close" : "closefrom", 2 };
        int fd, other;
        EncodedPath file;
        Masked<mode_t> mode;
        TRY_KEEPING(std::ssize(parts) != count - 1 ? typeError("A %s file_action tuple must have %d elements", what, count) : kind ? parseTuple(name, parts, 1, fd, other) : parseTuple(name, parts, 4, fd, file, other, mode));
        TRY(!!noneOrError(settingErrno(!kind ? posix_spawn_file_actions_addopen(&actions, fd, file, other, mode) : kind == 2 ? posix_spawn_file_actions_adddup2(&actions, fd, other) : (kind == 1 ? posix_spawn_file_actions_addclose : closeFromAction())(&actions, fd))));
    }
    std::optional<int> group;
    sigset_t mask, defaults;
    TRY(parseTuple(name, { givenGroup, givenMask ?: emptyTuple(), givenDefaults ?: emptyTuple() }, 3, group, mask, defaults));
#ifndef POSIX_SPAWN_SETSID
    int POSIX_SPAWN_SETSID = TRY(!startsSession || notImplementedError("%s: setsid unavailable on this platform", name));
#endif
    int flags = (resetsIds ? POSIX_SPAWN_RESETIDS : 0) | (startsSession ? POSIX_SPAWN_SETSID : 0) | (group && !posix_spawnattr_setpgroup(&attributes, *group) ? POSIX_SPAWN_SETPGROUP : 0)
        | (givenMask && !posix_spawnattr_setsigmask(&attributes, &mask) ? POSIX_SPAWN_SETSIGMASK : 0) | (givenDefaults && !posix_spawnattr_setsigdefault(&attributes, &defaults) ? POSIX_SPAWN_SETSIGDEF : 0);
    if (!isNone(scheduler)) {
#if !OS(DARWIN)
        std::optional<int> policy;
        Priority priority;
        TRY(asTuple(scheduler)->size() == 2 ? parseTuple(name, asTuple(scheduler)->span(), 2, policy, priority) : typeError("A scheduler tuple must have two elements"));
        TRY(!!noneOrError(settingErrno((policy ? posix_spawnattr_setschedpolicy(&attributes, *policy) : 0) ?: posix_spawnattr_setschedparam(&attributes, &priority))));
        flags |= POSIX_SPAWN_SETSCHEDPARAM | (policy ? POSIX_SPAWN_SETSCHEDULER : 0);
#else
        return notImplementedError("The scheduler option is not supported in this system.");
#endif
    }
    pid_t pid;
    TRY(noneOrError(settingErrno(posix_spawnattr_setflags(&attributes, flags))) && AUDIT("os.posix_spawn", path.object, argv, environment));
    args.handTo(path), passLimitsOn(path, false);
    int error = function(&pid, path.real().c_str(), &actions, &attributes, args.data(), variables.environment());
    return didSpawn(error ? 0 : pid), settingErrno(error) ? osError(path.object) : pyInt(pid);
}
DEF(posix, posix_spawn)(const Path& path, JSValue argv, JSValue environment, JSValue actions, JSValue group, bool resetsIds, bool startsSession, JSValue mask /* = { } */, JSValue defaults /* = { } */, JSValue scheduler)
{
    return spawn("posix_spawn", posix_spawn, path, argv, environment, actions, group, resetsIds, startsSession, mask, defaults, scheduler);
}
DEF(posix, posix_spawnp)(const Path& path, JSValue argv, JSValue environment, JSValue actions, JSValue group, bool resetsIds, bool startsSession, JSValue mask /* = { } */, JSValue defaults /* = { } */, JSValue scheduler)
{
    return spawn("posix_spawnp", posix_spawnp, path, argv, environment, actions, group, resetsIds, startsSession, mask, defaults, scheduler);
}
DEF(posix, kill)(int pid, ssize signal) { return noneIf(AUDIT("os.kill", pyInt(pid), pyInt(signal)) && noneOrError(kill(pid, signal)) && checkSignals()); }
DEF(posix, killpg)(int group, int signal) { return AUDIT("os.killpg", pyInt(group), pyInt(signal)) ? noneOrError(killpg(group, signal)) : JSValue(); }
static JSValue describeUsage(const rusage& u)
{
    return newStructSequence(TYPE(struct_rusage), { pyFloat(u.ru_utime.tv_sec + u.ru_utime.tv_usec * 1e-6), pyFloat(u.ru_stime.tv_sec + u.ru_stime.tv_usec * 1e-6), pyInt(u.ru_maxrss), pyInt(u.ru_ixrss), pyInt(u.ru_idrss),
        pyInt(u.ru_isrss), pyInt(u.ru_minflt), pyInt(u.ru_majflt), pyInt(u.ru_nswap), pyInt(u.ru_inblock), pyInt(u.ru_oublock), pyInt(u.ru_msgsnd), pyInt(u.ru_msgrcv), pyInt(u.ru_nsignals), pyInt(u.ru_nvcsw), pyInt(u.ru_nivcsw) });
}
DEF(posix, wait4)(int pid, int options)
{
    int status = 0;
    rusage usage { };
    JSValue result = TRY(intOrError(BLOCKING(wait4(pid, &status, options, &usage))));
    return WIFSTOPPED(status) && isStopForInspection(result.asInt32(), status >> 8) ? posix_wait4(pid, options) : tupleOf(result, pyInt(status), describeUsage(usage));
}
DEF(posix, wait3)(int options) { return posix_wait4(-1, options); }
DEF(posix, waitpid)(int pid, int options) { return asTuple(TRY(posix_wait4(pid, options)))->slice(0, 2); }
DEF(posix, wait)() { return posix_waitpid(-1, 0); }
DEF(posix, waitid)(int kind, int id, int options)
{
    siginfo_t info { };
    do
        TRY(!!noneOrError(BLOCKING(waitid(static_cast<idtype_t>(kind), id, &info, options))));
    while (info.si_pid && info.si_code == CLD_TRAPPED && isStopForInspection(info.si_pid, info.si_status));
    return info.si_pid ? newStructSequence(TYPE(waitid_result), { pyInt(info.si_pid), idObject(info.si_uid), pyInt(info.si_signo), pyInt(info.si_status), pyInt(info.si_code) }) : None;
}
DEF(posix, WCOREDUMP)(int status) { return pyBool(!!WCOREDUMP(status)); }
DEF(posix, WIFCONTINUED)(int status) { return pyBool(WIFCONTINUED(status)); }
DEF(posix, WIFSTOPPED)(int status) { return pyBool(WIFSTOPPED(status)); }
DEF(posix, WIFSIGNALED)(int status) { return pyBool(WIFSIGNALED(status)); }
DEF(posix, WIFEXITED)(int status) { return pyBool(WIFEXITED(status)); }
DEF(posix, WEXITSTATUS)(int status) { return pyInt(WEXITSTATUS(status)); }
DEF(posix, WTERMSIG)(int status) { return pyInt(WTERMSIG(status)); }
DEF(posix, WSTOPSIG)(int status) { return pyInt(WSTOPSIG(status)); }
DEF(posix, waitstatus_to_exitcode)(int status)
{
    if (WIFEXITED(status) || WIFSIGNALED(status))
        return pyInt(WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status));
    return WIFSTOPPED(status) ? valueError("process stopped by delivery of signal %i", WSTOPSIG(status)) : valueError("invalid wait status: %i", status);
}
static JSValue unlessErrno(const auto& function, const Path& path = { })
{
    errno = 0;
    long result = function();
    return result == -1 && errno ? noneOrError(-1, errno == EINVAL ? Path { } : path) : pyInt(result);
}
DEF(posix, nice)(int increment) { return unlessErrno(std::bind_front(nice, increment)); }
DEF(posix, getpriority)(int which, int who) { return unlessErrno(std::bind_front(getpriority, which, who)); }
DEF(posix, setpriority)(int which, int who, int priority) { return noneOrError(setpriority(which, who, priority)); }
DEF(posix, sched_get_priority_max)(int policy) { return intOrError(sched_get_priority_max(policy)); }
DEF(posix, sched_get_priority_min)(int policy) { return intOrError(sched_get_priority_min(policy)); }
DEF(posix, sched_yield)() { return noneOrError(allowingThreads(sched_yield)); }
DEF(posix, getpid)() { return pyInt(getpid()); }
DEF(posix, getppid)() { return pyInt(getppid()); }
DEF(posix, getpgrp)() { return pyInt(getpgrp()); }
DEF(posix, setpgrp)() { return noneOrError(setpgid(0, 0)); }
DEF(posix, getpgid)(int pid) { return intOrError(getpgid(pid)); }
DEF(posix, setpgid)(int pid, int group) { return noneOrError(setpgid(pid, group)); }
DEF(posix, getsid)(int pid) { return intOrError(getsid(pid)); }
DEF(posix, setsid)() { return noneOrError(setsid()); }
DEF(posix, getuid)() { return idObject(getuid()); }
DEF(posix, geteuid)() { return idObject(geteuid()); }
DEF(posix, getgid)() { return idObject(getgid()); }
DEF(posix, getegid)() { return idObject(getegid()); }
DEF(posix, setuid)(Uid id) { return noneOrError(setuid(id)); }
DEF(posix, seteuid)(Uid id) { return noneOrError(seteuid(id)); }
DEF(posix, setreuid)(Uid real, Uid effective) { return noneOrError(setreuid(real, effective)); }
DEF(posix, setgid)(Gid id) { return noneOrError(setgid(id)); }
DEF(posix, setegid)(Gid id) { return noneOrError(setegid(id)); }
DEF(posix, setregid)(Gid real, Gid effective) { return noneOrError(setregid(real, effective)); }
constexpr int maxGroups = 64 * 1024;
static JSValue listGroups(const auto& function)
{
    Vector<gid_t> groups(maxGroups);
    groups.shrink(TRY(intOrError(function(groups.size(), groups.mutableSpan().data()))).asInt32());
    return newList(groups.map(idObject).span());
}
DEF(posix, getgroups)() { return listGroups(getgroups); }
DEF(posix, getgrouplist)(const CString& user, Gid base)
{
    return listGroups([&](int count, gid_t* groups) { return getgrouplist(user, base, reinterpret_cast<std::conditional_t<isDarwin(), int*, gid_t*>>(groups), &count) < 0 ? -1 : count; });
}
DEF(posix, setgroups)(JSValue sequence)
{
    ssize count = TRY(isSequence(sequence) ? sequenceLength(sequence) : typeError("setgroups argument must be a sequence"));
    TRY(count <= maxGroups || valueError("too many groups"));
    Vector<gid_t> groups;
    for (ssize i = 0, mark = pool.size; i < count; ++i, drainPool(mark)) {
        JSValue item = TRY(sequenceItem(sequence, i));
        groups.append(TRY(hasIndex(item) ? toId(item, 'g') : typeError("groups must be integers")));
    }
    return noneOrError(setgroups(count, groups.span().data()));
}
DEF(posix, initgroups)(EncodedPath user, Gid group) { return noneOrError(initgroups(user, group)); }

// The system

DEF(posix, uname)()
{
    utsname u;
    return uname(&u) < 0 ? osError() : newStructSequence(TYPE(uname_result), { fsDecode(u.sysname), fsDecode(u.nodename), fsDecode(u.release), fsDecode(u.version), fsDecode(u.machine) });
}
DEF(posix, times)()
{
    tms t;
    double rate = sysconf(_SC_CLK_TCK), elapsed = times(&t);
    return newStructSequence(TYPE(times_result), { pyFloat(t.tms_utime / rate), pyFloat(t.tms_stime / rate), pyFloat(t.tms_cutime / rate), pyFloat(t.tms_cstime / rate), pyFloat(elapsed / rate) });
}
DEF(posix, putenv)(EncodedPath name, EncodedPath value) { return strchr(name, '=') ? valueError("illegal environment variable name") : AUDIT("os.putenv", name.bytes, value.bytes) ? noneOrError(setenv(name, value, 1)) : JSValue(); }
DEF(posix, unsetenv)(EncodedPath name) { return AUDIT("os.unsetenv", name.bytes) ? noneOrError(unsetenv(name)) : JSValue(); }
DEF(posix, strerror)(int code) { return decodeLocale(strerror(code)); }
static std::optional<int> configurationName(PyModule* module, JSString* table, JSValue name)
{
    if (isStr(name) && !(name = getItem(TRY(getAttr(module, table)), name)))
        return clearError(), valueError("unrecognized configuration name");
    return hasIndex(name) ? toCInt(name) : typeError("configuration names must be strings or integers");
}
DEF(posix, sysconf)(PyModule* module, JSValue name) { return unlessErrno(std::bind_front(sysconf, TRY(configurationName(module, ID(sysconf_names), name)))); }
DEF(posix, pathconf)(PyModule* module, const PathOrFd& path, JSValue name)
{
    int number = TRY(configurationName(module, ID(pathconf_names), name));
    return unlessErrno([&] { return path.isFd ? fpathconf(path.fd, number) : pathconf(path.real().c_str(), number); }, path);
}
DEF(posix, fpathconf)(PyModule* module, FileDescriptor fd, JSValue name) { return posix_pathconf(module, { { .fd = fd, .isFd = true } }, name); }
DEF(posix, confstr)(PyModule* module, JSValue name)
{
    int number = TRY(configurationName(module, ID(confstr_names), name));
    char buffer[PATH_MAX];
    errno = 0;
    return confstr(number, buffer, sizeof(buffer)) ? fsDecode(buffer) : noneOrError(-errno);
}
DEF(posix, getloadavg)()
{
    double load[3];
    return getloadavg(load, 3) == 3 ? tupleOf(pyFloat(load[0]), pyFloat(load[1]), pyFloat(load[2])) : raise(ty().OSError, "Load averages are unobtainable");
}
DEF(posix, urandom)(NonNegative size)
{
    PyBytes* result = TRY(newBytes(size));
    return fillRandom({ result->data(), static_cast<size_t>(size) }) ? result : nullptr;
}
DEF(posix, cpu_count)() { return pyInt(rt().config.cpuCount > 0 ? rt().config.cpuCount : sysconf(_SC_NPROCESSORS_ONLN)); }

[[maybe_unused]] static long* pointerTo(std::optional<long>& value) { return value ? &*value : nullptr; }
#if OS(LINUX)
struct PyStatxResult : PyObject {
    PY_CELL(PyStatxResult, PyObject)
    JSValue ifKnown(unsigned mask, JSValue value) { return s.stx_mask & mask ? value : None; }
    template<typename T> T recentField(size_t offset) { return *reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(&s) + offset); }
    struct statx s;
};
GETTER(statx_result, stx_mask)(PyStatxResult* self) { return pyInt(self->s.stx_mask); }
GETTER(statx_result, stx_blksize)(PyStatxResult* self) { return pyInt(self->s.stx_blksize); }
GETTER(statx_result, stx_attributes)(PyStatxResult* self) { return pyInt(self->s.stx_attributes); }
GETTER(statx_result, stx_attributes_mask)(PyStatxResult* self) { return pyInt(self->s.stx_attributes_mask); }
GETTER(statx_result, stx_rdev_major)(PyStatxResult* self) { return pyInt(self->s.stx_rdev_major); }
GETTER(statx_result, stx_rdev_minor)(PyStatxResult* self) { return pyInt(self->s.stx_rdev_minor); }
GETTER(statx_result, stx_dev_major)(PyStatxResult* self) { return pyInt(self->s.stx_dev_major); }
GETTER(statx_result, stx_dev_minor)(PyStatxResult* self) { return pyInt(self->s.stx_dev_minor); }
GETTER(statx_result, stx_rdev)(PyStatxResult* self) { return pyInt(makedev(self->s.stx_rdev_major, self->s.stx_rdev_minor)); }
GETTER(statx_result, stx_dev)(PyStatxResult* self) { return pyInt(makedev(self->s.stx_dev_major, self->s.stx_dev_minor)); }
GETTER(statx_result, stx_mode)(PyStatxResult* self) { return self->ifKnown(STATX_TYPE | STATX_MODE, pyInt(self->s.stx_mode)); }
GETTER(statx_result, stx_nlink)(PyStatxResult* self) { return self->ifKnown(STATX_NLINK, pyInt(self->s.stx_nlink)); }
GETTER(statx_result, stx_uid)(PyStatxResult* self) { return self->ifKnown(STATX_UID, pyInt(self->s.stx_uid)); }
GETTER(statx_result, stx_gid)(PyStatxResult* self) { return self->ifKnown(STATX_GID, pyInt(self->s.stx_gid)); }
GETTER(statx_result, stx_ino)(PyStatxResult* self) { return self->ifKnown(STATX_INO, pyInt(self->s.stx_ino)); }
GETTER(statx_result, stx_size)(PyStatxResult* self) { return self->ifKnown(STATX_SIZE, pyInt(self->s.stx_size)); }
GETTER(statx_result, stx_blocks)(PyStatxResult* self) { return self->ifKnown(STATX_BLOCKS, pyInt(self->s.stx_blocks)); }
GETTER(statx_result, stx_atime)(PyStatxResult* self) { return self->ifKnown(STATX_ATIME, inSeconds(self->s.stx_atime)); }
GETTER(statx_result, stx_atime_ns)(PyStatxResult* self) { return self->ifKnown(STATX_ATIME, inNanoseconds(self->s.stx_atime)); }
GETTER(statx_result, stx_btime)(PyStatxResult* self) { return self->ifKnown(STATX_BTIME, inSeconds(self->s.stx_btime)); }
GETTER(statx_result, stx_btime_ns)(PyStatxResult* self) { return self->ifKnown(STATX_BTIME, inNanoseconds(self->s.stx_btime)); }
GETTER(statx_result, stx_ctime)(PyStatxResult* self) { return self->ifKnown(STATX_CTIME, inSeconds(self->s.stx_ctime)); }
GETTER(statx_result, stx_ctime_ns)(PyStatxResult* self) { return self->ifKnown(STATX_CTIME, inNanoseconds(self->s.stx_ctime)); }
GETTER(statx_result, stx_mtime)(PyStatxResult* self) { return self->ifKnown(STATX_MTIME, inSeconds(self->s.stx_mtime)); }
GETTER(statx_result, stx_mtime_ns)(PyStatxResult* self) { return self->ifKnown(STATX_MTIME, inNanoseconds(self->s.stx_mtime)); }
GETTER(statx_result, stx_mnt_id)(PyStatxResult* self) { return self->ifKnown(0x1000, pyInt(self->recentField<uint64_t>(0x90))); }
GETTER(statx_result, stx_dio_mem_align)(PyStatxResult* self) { return self->ifKnown(0x2000, pyInt(self->recentField<uint32_t>(0x98))); }
GETTER(statx_result, stx_dio_offset_align)(PyStatxResult* self) { return self->ifKnown(0x2000, pyInt(self->recentField<uint32_t>(0x9c))); }
SLOT(statx_result, tp_repr)(JSValue self)
{
    StrBuilder builder;
    for (auto* field = statx_result_spec.members; field->name; ++field)
        TRY(builder.appendFormat("%s%s=%R", builder.isEmpty() ? "os.statx_result(" : ", ", field->name, getAttr(self, intern(field->name))));
    for (auto* field = statx_result_spec.getsets; field->name; ++field)
        TRY(isNone(field->get(self)) || builder.appendFormat(", %s=%R", field->name, field->get(self)));
    return builder.append(')'), builder.finish();
}
DEF(posix, statx)(const PathOrFd& path, Masked<unsigned> mask, int flags, DirFd directory, bool follows)
{
    TRY(checkCombination("statx", path, directory, follows));
    if (flags & (AT_SYMLINK_NOFOLLOW | AT_SYMLINK_FOLLOW | AT_EMPTY_PATH))
        return valueError(flags & (AT_SYMLINK_NOFOLLOW | AT_SYMLINK_FOLLOW) ? "use follow_symlinks kwarg instead of AT_SYMLINK_* flag" : "use dir_fd kwarg instead of AT_EMPTY_PATH flag");
    auto* result = make<PyStatxResult>(TYPE(statx_result));
    return BLOCKING(syscall(SYS_statx, path.isFd ? path.fd : +directory, path.isFd ? "" : +path, flags | noFollow(follows) | (path.isFd ? AT_EMPTY_PATH : 0), mask & 0x7fff, &result->s)) ? osError(path.object) : result;
}
DEF(posix, sendfile)(int to, int from, std::optional<long> offset, NonNegative count) { return intOrError(BLOCKING(sendfile(to, from, pointerTo(offset), count))); }
DEF(posix, splice)(int from, int to, NonNegative count, std::optional<long> fromOffset, std::optional<long> toOffset, unsigned flags) { return intOrError(BLOCKING(splice(from, pointerTo(fromOffset), to, pointerTo(toOffset), count, flags))); }
#else
DEF(bsd, sendfile, "(out_fd, in_fd, offset, count, headers=(), trailers=(), flags=0)")(int to, int from, long offset, NonNegative count, JSValue headers, JSValue trailers, int flags)
{
    BufferList parts[2];
    for (int i : { 0, 1 }) {
        for (JSValue item : *TRY(isSequence(i ? trailers : headers) ? toTuple(i ? trailers : headers) : typeError("sendfile() %s must be a sequence", i ? "trailers" : "headers")))
            TRY(parts[i].append(item, PyBUF_SIMPLE));
    }
    sf_hdtr extra { parts[0].vectors.begin(), static_cast<int>(parts[0].vectors.size()), parts[1].vectors.begin(), static_cast<int>(parts[1].vectors.size()) };
    off_t sent = count;
#if OS(DARWIN)
    TRY(std::ranges::none_of(parts[0].vectors, [&](auto& header) { return __builtin_add_overflow(sent, header.iov_len, &sent); }) || overflowError("sendfile() header is too large"));
    int result = BLOCKING(sendfile(from, to, offset, &sent, &extra, flags));
#else
    int result = BLOCKING(sendfile(from, to, offset, count, &extra, &sent, flags));
#endif
    return !result || (sent && (errno == EAGAIN || errno == EBUSY)) ? pyInt(sent) : osError();
}
SHARE(posix, bsd, sendfile)
DEF(posix, lchmod)(const Path& path, int mode) { return posix_chmod({ path }, mode, { }, false); }
DEF(posix, chflags)(const Path& path, Masked<unsigned long> flags, bool follows) { return AUDIT("os.chflags", path.object, pyInt(+flags)) ? noneOrError(BLOCKING((follows ? chflags : lchflags)(path, flags)), path) : JSValue(); }
DEF(posix, lchflags)(const Path& path, Masked<unsigned long> flags) { return posix_chflags(path, flags, false); }
#endif
#if OS(DARWIN)
DEF(posix, _fcopyfile)(int from, int to, int flags) { return noneOrError(allowingThreads([&] { return fcopyfile(from, to, nullptr, flags); })); }
#else
DEF(posix, copy_file_range)(int from, int to, NonNegative count, std::optional<long> fromOffset, std::optional<long> toOffset)
{
    return intOrError(BLOCKING(syscall(SYS_copy_file_range, from, pointerTo(fromOffset), to, pointerTo(toOffset), +count, 0)));
}
DEF(posix, pipe2)(int flags)
{
    int files[2];
    return pairOf(pipe2(files, flags), files);
}
DEF(posix, fdatasync)(FileDescriptor fd) { return noneOrError(BLOCKING(fdatasync(fd))); }
DEF(posix, posix_fallocate)(int fd, long offset, long length) { return noneOrError(BLOCKING(settingErrno(posix_fallocate(fd, offset, length)))); }
DEF(posix, posix_fadvise)(int fd, long offset, long length, int advice) { return noneOrError(BLOCKING(settingErrno(posix_fadvise(fd, offset, length, advice)))); }
DEF(posix, _clearenv)() { return AUDIT("os._clearenv") ? noneOrError(clearenv()) : JSValue(); }
DEF(posix, sched_getscheduler)(int pid) { return intOrError(sched_getscheduler(pid)); }
DEF(posix, sched_setscheduler)(int pid, int policy, Priority priority) { return noneOrError(sched_setscheduler(pid, policy, &priority)); }
DEF(posix, sched_setparam)(int pid, Priority priority) { return noneOrError(sched_setparam(pid, &priority)); }
DEF(posix, sched_getparam)(int pid)
{
    Priority priority;
    return sched_getparam(pid, &priority) ? osError() : newStructSequence(TYPE(sched_param), { pyInt(priority.sched_priority) });
}
DEF(posix, sched_rr_get_interval)(int pid)
{
    timespec interval;
    return sched_rr_get_interval(pid, &interval) ? osError() : inSeconds(interval);
}
DEF(posix, sched_setaffinity)(int pid, JSValue mask)
{
    std::vector<uint64_t> set(1);
    FOR_EACH(item, mask) {
        int64_t cpu = TRY(hasIndex(item) ? toInt64(item) : typeError("expected an iterator of ints, but iterator yielded %R", typeOf(item)));
        if (!isValidIndex(cpu, INT_MAX))
            return cpu < 0 ? valueError("negative CPU number") : overflowError("CPU number too large");
        set.resize(std::max<size_t>(set.size(), cpu / 64 + 1));
        set[cpu / 64] |= 1ULL << cpu % 64;
    }
    return noneOrError(sched_setaffinity(pid, set.size() * 8, reinterpret_cast<cpu_set_t*>(set.data())));
}
DEF(posix, sched_getaffinity)(int pid)
{
    cpu_set_t set[16];
    TRY(!!noneOrError(sched_getaffinity(pid, sizeof(set), set)));
    PySet* result = newSet();
    for (int cpu = 0, count = CPU_COUNT_S(sizeof(set), set); result->size() < count; ++cpu)
        TRY(!CPU_ISSET_S(cpu, sizeof(set), set) || result->add(pyInt(cpu)));
    return result;
}
DEF(posix, setresuid)(Uid real, Uid effective, Uid saved) { return noneOrError(setresuid(real, effective, saved)); }
DEF(posix, setresgid)(Gid real, Gid effective, Gid saved) { return noneOrError(setresgid(real, effective, saved)); }
static JSValue threeIds(int (*function)(uid_t*, uid_t*, uid_t*))
{
    uid_t real, effective, saved;
    return function(&real, &effective, &saved) ? osError() : tupleOf(idObject(real), idObject(effective), idObject(saved));
}
DEF(posix, getresuid)() { return threeIds(getresuid); }
DEF(posix, getresgid)() { return threeIds(getresgid); }
#if OS(LINUX)
#define XATTR(function, ...) BLOCKING(path.isFd ? f##function(path.fd, __VA_ARGS__) : (follows ? function : l##function)(path, __VA_ARGS__))
DEF(posix, getxattr)(const PathOrFd& path, const Path& name, bool follows)
{
    TRY(checkCombination("getxattr", path, { }, follows) && AUDIT("os.getxattr", path.object, name.object));
    PyBytes* value = newBytes(XATTR_SIZE_MAX);
    ssize size = XATTR(getxattr, name, value->data(), XATTR_SIZE_MAX);
    return size < 0 ? osError(path.object) : value->shrink(size);
}
DEF(posix, setxattr)(const PathOrFd& path, const Path& name, Buffer& value, int flags, bool follows)
{
    TRY(checkCombination("setxattr", path, { }, follows) && AUDIT("os.setxattr", path.object, name.object, newBytes(value.span()), pyInt(flags)));
    return noneOrError(XATTR(setxattr, name, value.data, value.length, flags), path);
}
DEF(posix, removexattr)(const PathOrFd& path, const Path& name, bool follows)
{
    return checkCombination("removexattr", path, { }, follows) && AUDIT("os.removexattr", path.object, name.object) ? noneOrError(XATTR(removexattr, name), path) : JSValue();
}
DEF(posix, listxattr)(const OptionalPath& path, bool follows)
{
    TRY(checkCombination("listxattr", path, { }, follows) && AUDIT("os.listxattr", path.object));
    TRY_OR(return newList(), !isEmbedded(path.chars()));
    std::string names(XATTR_LIST_MAX, 0);
    ssize size = XATTR(listxattr, names.data(), names.size());
    return size < 0 ? noneOrError(size, path) : size ? split(fsDecode(names.substr(0, size - 1)), characterStr(0)) : newList();
}
DEF(posix, getrandom)(ssize size, int flags) { return readWith(size, [&](void* buffer) { return syscall(SYS_getrandom, buffer, size, flags); }); }
DEF(posix, pidfd_open)(int pid, unsigned flags) { return intOrError(syscall(SYS_pidfd_open, pid, flags)); }
DEF(posix, setns)(FileDescriptor fd, int kind) { return noneOrError(withoutHelpers([&] { return setns(fd, kind); })); }
DEF(posix, unshare)(int flags) { return noneOrError(withoutHelpers([&] { return unshare(flags); })); }
#endif
DEF(posix, memfd_create)(EncodedPath name, Masked<unsigned> flags) { return intOrError(memfd_create(+name, +flags)); }
DEF(posix, eventfd)(unsigned value, int flags) { return intOrError(eventfd(value, flags)); }
DEF(posix, eventfd_read)(FileDescriptor fd)
{
    eventfd_t value;
    return BLOCKING(eventfd_read(fd, &value)) ? osError() : pyInt(value);
}
DEF(posix, eventfd_write)(FileDescriptor fd, uint64_t value) { return noneOrError(BLOCKING(eventfd_write(fd, value))); }
DEF(posix, timerfd_create)(int clock, int flags) { return intOrError(timerfd_create(clock, flags | TFD_CLOEXEC)); }
static JSValue useTimer(JSValue (*describe)(const timespec&), int fd, int flags = 0, std::optional<Nanoseconds> initial = { }, Nanoseconds interval = 0)
{
    itimerspec old, timer { { interval / 1'000'000'000, interval % 1'000'000'000 }, { initial.value_or(0) / 1'000'000'000, initial.value_or(0) % 1'000'000'000 } };
    return (initial ? timerfd_settime(fd, flags, &timer, &old) : timerfd_gettime(fd, &old)) ? osError() : tupleOf(describe(old.it_value), describe(old.it_interval));
}
DEF(posix, timerfd_settime)(FileDescriptor fd, int flags, double initial, double interval) { return useTimer(inSeconds, fd, flags, TRY(timeFromSeconds(pyFloat(initial), Round::Floor)), TRY(timeFromSeconds(pyFloat(interval), Round::Floor))); }
DEF(posix, timerfd_settime_ns)(FileDescriptor fd, int flags, int64_t initial, int64_t interval) { return useTimer(inNanoseconds, fd, flags, initial, interval); }
DEF(posix, timerfd_gettime)(FileDescriptor fd) { return useTimer(inSeconds, fd); }
DEF(posix, timerfd_gettime_ns)(FileDescriptor fd) { return useTimer(inNanoseconds, fd); }
#endif

// _posixsubprocess

static NEVER_INLINE pid_t runAfterVfork(const ScopedLambda<void()>& child)
{
    IGNORE_WARNINGS_BEGIN("deprecated-declarations")
    pid_t pid = vfork();
    IGNORE_WARNINGS_END
    if (!pid)
        child();
    return pid;
}

PY_MODULE(posixsubprocess, "_posixsubprocess")(PyModule*) { return true; }
DEF(posixsubprocess, fork_exec)(JSValue argv, JSValue executableList, bool closesFiles, PyTuple* passedFiles, JSValue directoryObject, JSValue environment, int stdinRead, int stdinWrite, int stdoutRead, int stdoutWrite, int stderrRead, int stderrWrite, int errorRead, int errorWrite, bool restoresSignals, bool startsSession, int processGroup, std::optional<Gid> group, JSValue extraGroups, std::optional<Uid> user, int mask, JSValue preexec)
{
    if (!isNone(preexec) && (rt().isFinalizing || !isMainInterpreter()))
        return rt().isFinalizing ? raise(ty().PythonFinalizationError, "preexec_fn not supported at interpreter shutdown") : runtimeError("preexec_fn not supported within subinterpreters");
    TRY(!closesFiles || errorWrite >= 3 || valueError("errpipe_write must be >= 3"));
    Vector<int> kept;
    for (JSValue file : *passedFiles) {
        TRY((isInt(file) && exactInt(file).isInt32() && clampToInt64(file) > (kept.isEmpty() ? -1 : kept.last())) || valueError("bad value(s) in fds_to_keep"));
        kept.append(clampToInt64(file));
    }
    StringArray executables, args, variables;
    TRY(executables.appendBytes(executableList));
    FastSequence given = TRY(FastSequence::of(unlessNone(argv) ?: emptyTuple(), "argv must be a tuple"));
    for (ssize i = 0, count = given.size(); i < count; ++i)
        args.append(TRY(count == given.size() ? fsConvert(given[i]) : runtimeError("args changed during iteration"))->chars());
    TRY_KEEPING((isNone(environment) ? variables.inheritEnvironment() : variables.appendBytes(environment)) && (isNone(extraGroups) || givesList(extraGroups) || typeError("setgroups argument must be a list")));
    Vector<gid_t> groups;
    for (JSValue item : isNone(extraGroups) ? Values { } : asList(extraGroups)->span()) {
        TRY(groups.size() == maxGroups ? valueError("too many extra_groups") : isInt(item) || typeError("extra_groups must be integers"));
        groups.append(TRY_OR(return (clearError(), valueError("invalid group id")), toId(item, 'g')));
    }
    PyBytes* directory = isNone(directoryObject) ? nullptr : TRY(realFile(fsConvert(directoryObject)));
    TRY(AUDIT("_posixsubprocess.fork_exec", executableList, argv, environment));
    executables.handTo("");
    if (size_t found = executables.strings.findIf([](auto& path) { return !access(path, X_OK); }); found != notFound)
        args.handTo(executables.strings[found]);
    char** argumentArray = args.data();
    char** variableArray = variables.isLeftToLibrary ? nullptr : variables.data();
    sigset_t allSignals, previousMask;
    const char* stage = "noexec";
    auto execute = [&] -> bool {
        for (int file : kept)
            TRY(file == errorWrite || !fcntl(file, F_SETFD, 0));
        for (int file : { stdinWrite, stdoutRead, stderrRead, errorRead })
            TRY(file == -1 || !close(file));
        TRY((stdoutWrite || (stdoutWrite = fcntl(0, F_DUPFD_CLOEXEC, 0)) >= 0) && (!isValidIndex(stderrWrite, 2) || (stderrWrite = fcntl(stderrWrite, F_DUPFD_CLOEXEC, 2)) >= 0));
        for (int target = -1; int file : { stdinRead, stdoutWrite, stderrWrite })
            TRY(file == ++target ? !fcntl(file, F_SETFD, 0) : file == -1 || dup2(file, target) >= 0);
        if (directory && chdir(directory->chars()))
            return !(stage = "noexec:chdir");
        if (mask >= 0)
            umask(mask);
        for (int signal = 1; signal < NSIG; ++signal) {
            if (struct sigaction action; !sigaction(signal, nullptr, &action) && (action.sa_handler == SIG_IGN ? restoresSignals && (signal == SIGPIPE || signal == SIGXFSZ) : action.sa_handler != SIG_DFL && isNone(preexec)))
                ::signal(signal, SIG_DFL);
        }
        pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
        TRY((!startsSession || setsid() >= 0) && (processGroup < 0 || !setpgid(0, processGroup)) && (isNone(extraGroups) || !setgroups(groups.size(), groups.span().data())));
        TRY((!group || !setregid(*group, *group)) && (!user || !setreuid(*user, *user)));
        stage = "";
        if (!isNone(preexec) && !call(preexec))
            return stage = "Exception occurred in preexec_fn.", !!(errno = 0);
        for (int first = 3, i = 0; closesFiles && i <= std::ssize(kept); first = std::max(i < std::ssize(kept) ? kept[i] + 1 : 0, 3), ++i)
            closeRange(first, i < std::ssize(kept) ? kept[i] - 1 : INT_MAX);
        int firstError = 0;
        for (auto& executable : executables.strings) {
            passLimitsOn(executable), execve(executable, argumentArray, variableArray ?: environ);
            firstError = firstError ?: errno == ENOENT || errno == ENOTDIR ? 0 : errno;
        }
        return !(errno = firstError ?: errno);
    };
    auto child = [&] {
        execute();
        const char number[] = { "0123456789abcdef"[errno >> 4 & 15], "0123456789abcdef"[errno & 15], ':', 0 };
        for (std::string_view text : { errno ? "OSError:" : "SubprocessError:", +number, stage })
            std::ignore = write(errorWrite, text.data(), text.size());
        _exit(255);
    };
    sigfillset(&allSignals);
    pthread_sigmask(SIG_BLOCK, isNone(preexec) ? &allSignals : nullptr, &previousMask);
    pid_t pid = !isNone(preexec) ? forkInterpreter() : user || group || !isNone(extraGroups) ? fork() : runAfterVfork(child);
    if (!pid)
        child();
    pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    return intOrError(pid);
}

// pwd, grp

PY_STRUCT(struct_passwd, "pwd.struct_passwd", pw_name, pw_passwd, pw_uid, pw_gid, pw_gecos, pw_dir, pw_shell)
PY_STRUCT(struct_group, "grp.struct_group", gr_name, gr_passwd, gr_gid, gr_mem)
static JSValue decodeOrNone(const char* text) { return text ? fsDecode(text) : None; }
static JSValue describe(passwd* p)
{
    return p ? newStructSequence(TYPE(struct_passwd), { decodeOrNone(p->pw_name), decodeOrNone(p->pw_passwd), idObject(p->pw_uid), idObject(p->pw_gid), decodeOrNone(p->pw_gecos), decodeOrNone(p->pw_dir), decodeOrNone(p->pw_shell) }) : nullptr;
}
static JSValue describe(group* g)
{
    PyList* members = newList();
    for (char** member = TRY(g)->gr_mem; WTF::unalignedLoad<char*>(member); ++member)
        members->append(fsDecode(WTF::unalignedLoad<char*>(member)));
    return newStructSequence(TYPE(struct_group), { fsDecode(g->gr_name), decodeOrNone(g->gr_passwd), idObject(g->gr_gid), members });
}
static JSValue describeAll(auto start, auto next, auto end)
{
    PyList* result = newList();
    for (StaticResult started([&] { return start(), true; }); JSValue entry = describe(next());)
        result->append(entry);
    return end(), result;
}
PY_MODULE(pwd, "pwd")(PyModule* module) { return module->add(TYPE(struct_passwd)); }
DEF(pwd, getpwuid)(JSValue value)
{
    uid_t id = TRY_OR(return swallow(ty().OverflowError) ? raise(ty().KeyError, "getpwuid(): uid not found") : Failure { }, toId(value, 'u'));
    return describe(StaticResult(std::bind_front(getpwuid, id))) ?: raise(ty().KeyError, "getpwuid(): uid not found: %S", idObject(id));
}
DEF(pwd, getpwnam)(StrObject name) { return describe(StaticResult(std::bind_front(getpwnam, TRY(fsConvert(name))->chars()))) ?: raise(ty().KeyError, "getpwnam(): name not found: %R", name.value); }
DEF(pwd, getpwall)() { return describeAll(setpwent, getpwent, endpwent); }
PY_MODULE(grp, "grp")(PyModule* module) { return module->add(TYPE(struct_group)); }
DEF(grp, getgrgid)(Gid id) { return describe(StaticResult(std::bind_front(getgrgid, id))) ?: raise(ty().KeyError, "getgrgid(): gid not found: %S", idObject(id)); }
DEF(grp, getgrnam)(StrObject name) { return describe(StaticResult(std::bind_front(getgrnam, TRY(fsConvert(name))->chars()))) ?: raise(ty().KeyError, "getgrnam(): name not found: %R", name.value); }
DEF(grp, getgrall)() { return describeAll(setgrent, getgrent, endgrent); }

// resource

PY_MACROS(addResourceConstants, RLIMIT_CPU, RLIMIT_FSIZE, RLIMIT_DATA, RLIMIT_STACK, RLIMIT_CORE, RLIMIT_NOFILE, RLIMIT_OFILE, RLIMIT_VMEM, RLIMIT_AS, RLIMIT_RSS, RLIMIT_NPROC, RLIMIT_MEMLOCK, RLIMIT_SBSIZE,
    RLIMIT_MSGQUEUE, RLIMIT_NICE, RLIMIT_RTPRIO, RLIMIT_RTTIME, RLIMIT_SIGPENDING, RUSAGE_SELF, RUSAGE_CHILDREN, RUSAGE_BOTH, RUSAGE_THREAD, RLIMIT_SWAP, RLIMIT_NPTS, RLIMIT_KQUEUES, RLIMIT_NTHR,
    RLIMIT_THREADS, RLIMIT_UMTXP, RLIMIT_PIPEBUF)
static std::optional<rlim_t> toLimit(JSValue value)
{
    if (intSign(value = TRY(toIndex(value))) >= 0 || clampToInt64(value) != static_cast<int64_t>(RLIM_INFINITY))
        return toUnsignedArgument(value, "rlim_t");
    TRY(deprecationWarning("Use RLIM_INFINITY instead of negative limit value."));
    return RLIM_INFINITY;
}
static std::optional<rlimit> toLimits(JSValue value)
{
    PyTuple* limits = TRY(toTuple(value));
    TRY(limits->size() == 2 || valueError("expected a tuple of 2 integers"));
    return rlimit { TRY(toLimit(limits->at(0))), TRY(toLimit(limits->at(1))) };
}
static bool checkResource(int resource) { return isValidIndex(resource, RLIM_NLIMITS) || valueError("invalid resource specified"); }
PY_MODULE(resource, "resource")(PyModule* module)
{
    for (auto [name, value] : { std::pair { "RLIM_INFINITY", RLIM_INFINITY }, { "RLIM_SAVED_CUR", RLIM_SAVED_CUR }, { "RLIM_SAVED_MAX", RLIM_SAVED_MAX } })
        module->add(name, value);
    return module->add("error", ty().OSError) && module->add(TYPE(struct_rusage)) && addResourceConstants(module->dict);
}
DEF(resource, getrusage)(int who)
{
    rusage usage;
    return !getrusage(who, &usage) ? describeUsage(usage) : errno == EINVAL ? valueError("invalid who parameter") : osError();
}
DEF(resource, getrlimit)(int resource)
{
    rlimit limits;
    return checkResource(resource) && noneOrError(getLimit(resource, limits)) ? tupleOf(pyInt(limits.rlim_cur), pyInt(limits.rlim_max)) : nullptr;
}
DEF(resource, setrlimit)(int resource, JSValue value)
{
    TRY(checkResource(resource) && AUDIT("resource.setrlimit", pyInt(resource), value));
    rlimit limits = TRY(toLimits(value));
    return !setLimit(resource, limits) ? None : errno == EINVAL ? valueError("current limit exceeds maximum limit") : errno == EPERM ? valueError("not allowed to raise maximum limit") : osError();
}
#if OS(LINUX)
DEF(resource, prlimit)(int pid, int resource, JSValue value)
{
    TRY(checkResource(resource) && AUDIT("resource.prlimit", pyInt(pid), pyInt(resource), value));
    rlimit old, limits = isNone(value) ? rlimit { } : TRY(toLimits(value));
    if (pid && pid != getpid() ? syscall(SYS_prlimit64, pid, resource, isNone(value) ? nullptr : &limits, &old) : getLimit(resource, old) || (!isNone(value) && setLimit(resource, limits)))
        return errno == EINVAL ? valueError("current limit exceeds maximum limit") : osError();
    return tupleOf(pyInt(old.rlim_cur), pyInt(old.rlim_max));
}
#endif
DEF(resource, getpagesize)() { return pyInt(getpagesize()); }

// fcntl

PY_MACROS(addFcntlConstants, LOCK_SH, LOCK_EX, LOCK_NB, LOCK_UN, LOCK_MAND, LOCK_READ, LOCK_WRITE, LOCK_RW, F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD, F_SETFD, F_GETFL, F_SETFL, F_GETLK, F_SETLK, F_SETLKW, F_OFD_GETLK,
    F_OFD_SETLK, F_OFD_SETLKW, F_GETOWN, F_SETOWN, F_GETPATH, F_GETSIG, F_SETSIG, F_RDLCK, F_WRLCK, F_UNLCK, F_GETLK64, F_SETLK64, F_SETLKW64, FASYNC, F_SETLEASE, F_GETLEASE, F_NOTIFY, F_DUPFD_QUERY, F_EXLCK,
    F_SHLCK, F_SETPIPE_SZ, F_GETPIPE_SZ, FICLONE, FICLONERANGE, F_GETOWN_EX, F_SETOWN_EX, F_GET_RW_HINT, F_SET_RW_HINT, F_GET_FILE_RW_HINT, F_SET_FILE_RW_HINT,
    RWH_WRITE_LIFE_NOT_SET, RWH_WRITE_LIFE_NONE, RWH_WRITE_LIFE_SHORT, RWH_WRITE_LIFE_MEDIUM, RWH_WRITE_LIFE_LONG, RWH_WRITE_LIFE_EXTREME, F_FULLFSYNC, F_NOCACHE, F_DUP2FD, F_DUP2FD_CLOEXEC, F_READAHEAD,
    F_RDAHEAD, F_ISUNIONSTACK, F_KINFO, F_CLOSEM, F_MAXFD, F_GETNOSIGPIPE, F_SETNOSIGPIPE, FD_CLOEXEC, DN_ACCESS, DN_MODIFY, DN_CREATE, DN_DELETE, DN_RENAME, DN_ATTRIB, DN_MULTISHOT, F_ADD_SEALS, F_GET_SEALS,
    F_SEAL_SEAL, F_SEAL_SHRINK, F_SEAL_GROW, F_SEAL_WRITE, F_SEAL_FUTURE_WRITE)
static JSValue control(const char* name, JSValue argument, bool mayMutate, const auto& function)
{
    constexpr std::string_view guard("\x00\xfa\x69\xc4\x67\xa3\x6c\x58", 8);
    TextOrBuffer data;
    if (!isStr(argument) && !hasBuffer(argument))
        return typeError("%s() argument 3 must be an integer, a bytes-like object, or a string, not %T", name, argument);
    bool mutates = mayMutate && !isStr(argument) && data.acquire(argument, PyBUF_WRITABLE);
    TRY(mutates || ((!hasError() || swallow(ty().BufferError)) && parseTuple(name, { argument }, 1, data)));
    std::string copy = std::string(textOf(data.span())).append(guard).append(1024, 0);
    JSValue result = TRY(intOrError(BLOCKING(function(copy.data()))));
    if (mutates)
        memcpy(data.data, copy.data(), data.length);
    if (copy.compare(data.length, guard.size(), guard))
        return systemError("Possible stack corruption in %s() due to buffer overflow. Provide %s argument of sufficient size as determined by the operation.", name, mutates ? "a writable buffer" : "an");
    return mutates ? result : newBytes(copy.substr(0, data.length));
}
PY_MODULE(fcntl, "fcntl")(PyModule* module)
{
#if OS(LINUX)
    ADD_CONSTANTS(module, F_OWNER_TID, F_OWNER_PID, F_OWNER_PGRP);
#endif
    return addFcntlConstants(module->dict);
}
DEF(fcntl, fcntl)(FileDescriptor fd, int command, JSValue argument = { })
{
    TRY(AUDIT("fcntl.fcntl", pyInt(+fd), pyInt(command), orNone(argument)));
    if (argument && !hasIndex(argument))
        return control("fcntl", argument, false, std::bind_front(fcntl, +fd, command));
    int number = TRY(toUInt64Masked(argument ?: pyInt(0)));
    return intOrError(BLOCKING(fcntl(fd, command, number)));
}
DEF(fcntl, ioctl)(FileDescriptor fd, Masked<unsigned long> request, JSValue argument /* = { } */, bool mayMutate)
{
    TRY(AUDIT("fcntl.ioctl", pyInt(+fd), pyInt(+request), orNone(argument)));
    if (argument && !hasIndex(argument))
        return control("ioctl", argument, mayMutate, std::bind_front(ioctl, +fd, +request));
    int number = TRY(toCInt(argument ?: pyInt(0)));
    return intOrError(BLOCKING(ioctl(fd, request, number)));
}
DEF(fcntl, flock)(FileDescriptor fd, int operation) { return AUDIT("fcntl.flock", pyInt(+fd), pyInt(operation)) ? noneOrError(BLOCKING(flock(fd, operation))) : JSValue(); }
DEF(fcntl, lockf)(FileDescriptor fd, int command, JSValue length /* = { } */, JSValue start /* = { } */, int whence)
{
    TRY(AUDIT("fcntl.lockf", pyInt(+fd), pyInt(command), orNone(length), orNone(start), pyInt(whence)) && (command == LOCK_UN || (command & (LOCK_SH | LOCK_EX)) || valueError("unrecognized lockf argument")));
    struct flock lock { };
    lock.l_type = command == LOCK_UN ? F_UNLCK : command & LOCK_SH ? F_RDLCK : F_WRLCK;
    lock.l_start = TRY(toInt64(start ?: pyInt(0)));
    lock.l_len = TRY(toInt64(length ?: pyInt(0)));
    lock.l_whence = whence;
    return noneOrError(BLOCKING(fcntl(fd, command & LOCK_NB ? F_SETLK : F_SETLKW, &lock)));
}

#include "PyPosix.inc"

} // namespace JSC::Py
