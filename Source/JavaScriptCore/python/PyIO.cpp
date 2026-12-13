#include "config.h"
#include "Py.h"
#include "PyCode.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace JSC::Py {

constexpr ssize DEFAULT_BUFFER_SIZE = 128 * KB;
constexpr ssize wouldBlock = -2;
static JSValue unsupportedOperation() { return STATE(newExceptionType("io.UnsupportedOperation", tupleOf(ty().OSError, ty().ValueError))); }
static Failure unsupported(const char* message) { return raise(unsupportedOperation(), message); }
static Failure closedError() { return valueError("I/O operation on closed file."); }
static Failure uninitialized() { return valueError("I/O operation on uninitialized object"); }
static bool flush(JSValue file) { return TRY(!!callMethod(file, ID(flush))); }
static JSValue orChain(PyException* earlier, JSValue result) { return earlier ? chainError(earlier) : result; }
static auto retrying(const auto& function)
{
    auto result = function();
    for (; !result && errorMatches(ty().OSError) && isSame(castSelf<PyOSError*>(currentError())->errorNumber, pyInt(EINTR)); result = function())
        clearError();
    return result;
}
static PyBytes* expectBytes(JSValue value, PyType* error, const char* message) { return isBytes(TRY(value)) ? asBytesObject(value) : raise(error, message, value); }
static ssize lineLength(Bytes bytes) { return textOf(bytes).find('\n') + 1 ?: bytes.size(); }
static Bytes atMost(Bytes bytes, ssize limit) { return bytes.first(std::min<size_t>(bytes.size(), limit)); }
static bool usesOwnMethod(JSValue object, const ClassInfo* info, JSString* name) { return typeOf(object)->spec && typeOf(object)->layout.classInfo == info && instanceAttr(asObject(object), name) == JSValue(); }
static Maybe nameOfStream(JSValue self) { return getOptionalAttr(self, ID(name)) ?: swallow(ty().ValueError) ? Maybe(JSValue()) : std::nullopt; }
static JSValue unlessReentered(JSValue self, const auto& function)
{
    ReprGuard guard(self);
    return guard.isRecursive ? runtimeError("reentrant call inside %.100s.__repr__", self) : JSValue(function());
}
static JSValue reprWithName(JSValue self, const auto& function)
{
    JSValue name = TRY(nameOfStream(self));
    return name ? unlessReentered(self, std::bind_front(function, name)) : function(name);
}


PY_TYPE(IOBase, "_io._IOBase", PyInstance, object)
static Truth isMarkedClosed(JSValue self) { return hasAttr(self, ID(__IOBase_closed)); }
static bool checkOpen(JSValue self) { return !TRY(isTrue(TRY(getOptionalAttr(self, ID(closed))) ?: False)) || closedError(); }
static JSValue require(JSValue self, JSString* ability) { return SUCCEEDS(TRY(callMethod(self, ability)) == True) ? True : raise(unsupportedOperation(), "File or stream is not %U.", ability); }
DEF(IOBase, seek)(JSValue, int, int /* = 0 */) { return unsupported("seek"); }
DEF(IOBase, tell)(JSValue self) { return callAttr(self, ID(seek), pyInt(0), pyInt(1)); }
DEF(IOBase, truncate)(JSValue, JSValue) { return unsupported("truncate"); }
DEF(IOBase, flush)(JSValue self) { return TRY(isMarkedClosed(self)) ? closedError() : None; }
DEF(IOBase, close)(JSValue self)
{
    if (TRY(isMarkedClosed(self)))
        return None;
    flush(self);
    PyException* error = takeError();
    return orChain(error, noneIf(setAttr(self, ID(__IOBase_closed), True)));
}
SLOT(IOBase, tp_finalize)(JSValue self)
{
    bool isOpen = TIDY(isTrue(getAttr(self, ID(closed)))) == false;
    clearError();
    if (isOpen && !setAttr(self, ID(_finalizing), True))
        clearError();
    if (isOpen && !callMethod(self, ID(close)))
        reportUnraisable("Exception ignored while finalizing file %R", self);
}
DEF(IOBase, seekable)(JSValue) { return False; }
ALIAS(IOBase, readable, IOBase, seekable)
ALIAS(IOBase, writable, IOBase, seekable)
DEF(IOBase, _checkClosed)(JSValue self) { return noneIf(checkOpen(self)); }
DEF(IOBase, _checkSeekable)(JSValue self) { return require(self, ID(seekable)); }
DEF(IOBase, _checkReadable)(JSValue self) { return require(self, ID(readable)); }
DEF(IOBase, _checkWritable)(JSValue self) { return require(self, ID(writable)); }
DEF(IOBase, fileno)(JSValue) { return unsupported("fileno"); }
DEF(IOBase, isatty)(JSValue self) { return checkOpen(self) ? False : JSValue(); }
DEF(IOBase, __enter__)(JSValue self) { return checkOpen(self) ? self : JSValue(); }
DEF(IOBase, __exit__, "(*args, /)")(JSValue self, const Args&) { return callMethod(self, ID(close)); }
DEF(IOBase, readline)(JSValue self, SizeOrNone limit)
{
    JSValue peek = TRY(getOptionalAttr(self, ID(peek)));
    BytesBuilder line;
    for (PoolMark mark; limit < 0 || line.size() < limit; mark.reset()) {
        PyBytes* ahead = peek ? TRY(expectBytes(retrying([&] { return call(peek, pyInt(1)); }), ty().OSError, "peek() should have returned a bytes object, not '%.200s'")) : emptyBytes();
        ssize count = lineLength(atMost(ahead->span(), limit - line.size())) ?: 1;
        mark.reset();
        PyBytes* data = TRY(expectBytes(retrying([&] { return callAttr(self, ID(read), pyInt(count)); }), ty().OSError, "read() should have returned a bytes object, not '%.200s'"));
        line.append(data->span());
        if (!data->size() || data->span().back() == '\n')
            break;
    }
    return line.finish();
}
USE_SLOT(IOBase, tp_iter, IOBase___enter__)
SLOT(IOBase, tp_iternext)(JSValue self)
{
    JSValue line = TRY(callMethod(self, ID(readline)));
    return TRY(length(line)) ? line : JSValue();
}
DEF(IOBase, readlines)(JSValue self, SizeOrNone hint)
{
    if (hint <= 0)
        return toList(self);
    PyList* result = newList();
    FOR_EACH(line, self) {
        if (result->append(line); (hint.value -= TRY(length(line))) < 0)
            break;
    }
    return result;
}
DEF(IOBase, writelines)(JSValue self, JSValue lines)
{
    TRY(checkOpen(self));
    FOR_EACH(line, lines)
        TRY(!!retrying([&] { return callMethod(self, ID(write), line); }));
    return None;
}
USE_GETSET(IOBase, __dict__, genericGetDict, nullptr)
GETTER(IOBase, closed)(JSValue self) { return pyBool(isMarkedClosed(self)); }

PY_TYPE(RawIOBase, "_io._RawIOBase", PyInstance, IOBase)
DEF(RawIOBase, read)(JSValue self, ssize count)
{
    if (count < 0)
        return callMethod(self, ID(readall));
    PyByteArray* buffer = newByteArray({ });
    TRY(buffer->resize(count));
    ssize filled = TRY(toSize(TRY_OR(return None, unlessNone(TRY(callMethod(self, ID(readinto), buffer)))), ty().ValueError));
    return !isValidIndex(filled, count + 1) ? valueError("readinto returned %zd outside buffer size %zd", filled, count) : buffer->resize(filled) ? callMethod(buffer, ID(take_bytes)) : JSValue();
}
DEF(RawIOBase, readall)(JSValue self)
{
    for (BytesBuilder result;;) {
        PoolScope scope;
        JSValue data = TRY(retrying([&] { return callAttr(self, ID(read), pyInt(DEFAULT_BUFFER_SIZE)); }));
        if (isNone(data) || !TRY(expectBytes(data, ty().TypeError, "read() should return bytes"))->size())
            return isNone(data) && !result.size() ? data : result.finish();
        result.append(asBytesObject(data)->span());
    }
}
DEF(RawIOBase, readinto, "(*args, /)")(JSValue, const Args&) { return raiseObject(ty().NotImplementedError); }
ALIAS(RawIOBase, write, RawIOBase, readinto)

PY_TYPE(BufferedIOBase, "_io._BufferedIOBase", PyInstance, IOBase)
static JSValue readIntoWith(JSValue self, JSString* method, Buffer& buffer)
{
    PyBytes* data = TRY(expectBytes(callAttr(self, method, pyInt(buffer.length)), ty().TypeError, "read() should return bytes"));
    if (data->size() > buffer.length)
        return valueError("read() returned too much data: %zd bytes requested, %zd returned", buffer.length, data->size());
    memcpy(buffer.data, data->data(), data->size());
    return pyInt(data->size());
}
DEF(BufferedIOBase, detach)(JSValue) { return unsupported("detach"); }
DEF(BufferedIOBase, read)(JSValue, int) { return unsupported("read"); }
DEF(BufferedIOBase, read1)(JSValue, int) { return unsupported("read1"); }
DEF(BufferedIOBase, write)(JSValue, JSValue) { return unsupported("write"); }
DEF(BufferedIOBase, readinto)(JSValue self, WritableBuffer& buffer) { return readIntoWith(self, ID(read), buffer); }
DEF(BufferedIOBase, readinto1)(JSValue self, WritableBuffer& buffer) { return readIntoWith(self, ID(read1), buffer); }

PY_TYPE(TextIOBase, "_io._TextIOBase", PyInstance, IOBase)
SHARE(TextIOBase, BufferedIOBase, detach, read)
DEF(TextIOBase, readline)(JSValue, int) { return unsupported("readline"); }
DEF(TextIOBase, write)(JSValue, const CString&) { return unsupported("write"); }
static JSValue none(JSValue) { return None; }
USE_GETSET(TextIOBase, encoding, none, nullptr)
USE_GETSET(TextIOBase, newlines, none, nullptr)
USE_GETSET(TextIOBase, errors, none, nullptr)

// FileIO

struct PyFileIO : PyObject {
    PY_CELL(PyFileIO, PyObject)
    bool needsFinalizing() { return file >= 0 || !typeOf(this)->spec; }
    bool checkOpen() { return file >= 0 || valueError("I/O operation on closed file"); }
    bool checkReadable() { return checkOpen() && (isReadable || unsupported("File not open for reading")); }
    bool checkWritable() { return checkOpen() && (isWritable || unsupported("File not open for writing")); }
    bool close()
    {
        hasStatus = false;
        int closing = std::exchange(file, -1);
        return closing < 0 || !allowingThreads([&] { return ::close(closing); }) || osError();
    }
    static Size transferred(ssize count) { return count >= 0 ? count : errno == EAGAIN ? Size(wouldBlock) : osError(); }
    Size read(std::span<uint8_t> buffer) { return transferred(TRY(retryingCall([&, file = file] { return ::read(file, buffer.data(), std::min<size_t>(buffer.size(), INT_MAX)); }))); }
    Size write(Bytes buffer) { return transferred(TRY(retryingCall([&, file = file] { return ::write(file, buffer.data(), std::min<size_t>(buffer.size(), INT_MAX)); }))); }
    Size seek(ssize position, int whence)
    {
        ssize result = lseek(file, position, whence);
        isSeekable = isSeekable.value_or(result >= 0);
        return result < 0 ? osError() : Size(result);
    }
    const char* mode() { return &"xb\0\0xb+\0ab\0\0ab+\0wb\0\0wb+\0rb\0\0rb+"[(kind == 'x' ? 0 : kind == 'a' ? 8 : kind == 'w' ? 16 : 24) + 4 * (isReadable && isWritable)]; }
    bool open(JSValue name, const CString& mode, bool closes, JSValue opener);
    int file { -1 };
    char kind { 'w' };
    bool isReadable { false };
    bool isWritable { false };
    bool closesFile { true };
    bool isFinalizing { false };
    bool hasStatus { false };
    Truth isSeekable;
    struct stat status;
};
static JSValue countOrNone(ssize count) { return count == wouldBlock ? None : pyInt(count); }

PY_TYPE(FileIO, "_io.FileIO", PyFileIO, RawIOBase)
INIT(FileIO)(PyFileIO* self, JSValue name, const CString& mode, bool closesFile, JSValue opener)
{
    TRY(self->closesFile ? self->close() : self->file = -1);
    TRY(!name.isBoolean() || warn(ty().RuntimeWarning, STR("bool is used as a file descriptor")));
    auto given = hasIndex(name) ? toCInt(name) : std::nullopt;
    if (given && given < 0)
        return valueError("negative file descriptor");
    clearError();
    PyBytes* path = given ? nullptr : TRY(fsConvert(name));
    int kinds = 0, pluses = 0;
    for (char c : mode.view()) {
        if (!strchr("xrwab+", c))
            return valueError("invalid mode: %.200s", mode);
        if ((pluses += c == '+') > 1 || (kinds += c != 'b' && c != '+' && (self->kind = c)) > 1)
            break;
    }
    if (kinds != 1 || pluses > 1)
        return valueError("Must have exactly one of create/read/write/append mode and at most one plus");
    self->isReadable |= pluses || self->kind == 'r';
    self->isWritable |= pluses || self->kind != 'r';
    int flags = O_CLOEXEC | (!self->isWritable ? O_RDONLY : self->isReadable ? O_RDWR : O_WRONLY) | (self->kind == 'r' ? 0 : O_CREAT | (self->kind == 'x' ? O_EXCL : self->kind == 'w' ? O_TRUNC : O_APPEND));
    TRY(AUDIT("open", name, newStr(mode), pyInt(flags)));
    self->closesFile = closesFile || path;
    if (path && !closesFile)
        return valueError("Cannot use closefd=False with file name");
    if (path && !isNone(opener)) {
        PoolScope scope;
        JSValue result = TRY(call(opener, name, pyInt(flags)));
        int file = TRY(isInt(result) ? toCInt(result) : typeError("expected integer from opener"));
        TRY(file >= 0 || valueError("opener returned %d", file));
        fcntl(self->file = file, F_SETFD, FD_CLOEXEC);
    } else if ((self->file = path ? TRY(openFile(AT_FDCWD, path->chars(), flags, 0666)) : *given) < 0)
        return osError(name);
    watch(self);
    self->hasStatus = !fstat(self->file, &self->status);
    if ((self->hasStatus ? !S_ISDIR(self->status.st_mode) || (errno = EISDIR, osError(name)) : errno != EBADF || osError()) && setAttr(self, ID(name), name)
        && (self->kind != 'a' || self->seek(0, SEEK_END) || (errno == ESPIPE && swallow(ty().OSError))))
        return true;
    PyException* error = takeError();
    path ? self->close() : self->file = -1;
    return chainError(error);
}
DEF(FileIO, _dealloc_warn)(PyFileIO* self, JSValue source)
{
    if (ErrorSaver saver; self->file >= 0 && self->closesFile && !warn(ty().ResourceWarning, format("unclosed file %R", source), 1, source) && errorMatches(ty().Warning))
        reportUnraisable("Exception ignored while finalizing file %R", self);
    return None;
}
DEF(FileIO, close)(PyFileIO* self)
{
    SUCCEEDS(IOBase_close(self));
    PyException* error = takeError();
    if (self->isFinalizing)
        FileIO__dealloc_warn(self, self);
    return orChain(error, noneIf(self->closesFile ? self->close() : self->file = -1));
}
DEF(FileIO, fileno)(PyFileIO* self) { return self->checkOpen() ? pyInt(self->file) : JSValue(); }
DEF(FileIO, readable)(PyFileIO* self) { return self->checkOpen() ? pyBool(self->isReadable) : JSValue(); }
DEF(FileIO, writable)(PyFileIO* self) { return self->checkOpen() ? pyBool(self->isWritable) : JSValue(); }
DEF(FileIO, seekable)(PyFileIO* self) { return self->checkOpen() ? pyBool(self->isSeekable = self->isSeekable ?: lseek(self->file, 0, SEEK_CUR) >= 0) : JSValue(); }
DEF(FileIO, readinto)(PyFileIO* self, WritableBuffer& buffer) { return self->checkReadable() ? countOrNone(TRY(self->read(buffer.mutableSpan()))) : JSValue(); }
DEF(FileIO, readall)(PyFileIO* self)
{
    TRY(self->checkReadable());
    ssize expected = self->hasStatus && self->status.st_size > 0 ? self->status.st_size + 1 : 8 * KB;
    if (ssize position = expected > 65536 ? lseek(self->file, 0, SEEK_CUR) : 0; isValidIndex(position, expected))
        expected -= position;
    for (BytesBuilder result;;) {
        ssize used = result.size();
        ssize room = used < expected ? expected - used : std::max<ssize>(used >> 3, 8 * KB);
        ssize count = TRY(self->read({ TRY_OR(return result.finish(), result.extend(room)), static_cast<size_t>(room) }));
        result.shrink(used + std::max<ssize>(count, 0));
        if (count <= 0)
            return count && !used ? None : result.finish();
    }
}
DEF(FileIO, read)(PyFileIO* self, SizeOrNone size)
{
    if (size < 0)
        return FileIO_readall(self);
    PyBytes* result = TRY(self->checkReadable() ? newBytes(size) : nullptr);
    ssize count = TRY(self->read({ result->data(), static_cast<size_t>(size) }));
    return count < 0 ? None : result->shrink(count);
}
DEF(FileIO, write)(PyFileIO* self, Buffer& data) { return self->checkWritable() ? countOrNone(TRY(self->write(data.span()))) : JSValue(); }
DEF(FileIO, seek)(PyFileIO* self, JSValue position, int whence) { return self->checkOpen() ? pyInt(self->seek(TRY(toInt64(position)), whence)) : JSValue(); }
DEF(FileIO, tell)(PyFileIO* self) { return FileIO_seek(self, pyInt(0), SEEK_CUR); }
DEF(FileIO, truncate)(PyFileIO* self, JSValue size)
{
    TRY(self->checkWritable() && (size = unlessNone(size) ?: FileIO_tell(self)));
    self->hasStatus = false;
    return ftruncate(self->file, TRY(toInt64(size))) ? osError() : size;
}
SLOT(FileIO, tp_repr)(PyFileIO* self)
{
    if (self->file < 0)
        return format("<%.100s [closed]>", self);
    return reprWithName(self, [&](JSValue name) { return format("<%.100s %s=%R mode='%s' closefd=%R>", self, name ? "name" : "fd", name ?: pyInt(self->file), self->mode(), pyBool(self->closesFile)); });
}
DEF(FileIO, isatty)(PyFileIO* self) { return self->checkOpen() ? pyBool(!!isatty(self->file)) : JSValue(); }
DEF(FileIO, _isatty_open_only)(PyFileIO* self) { return self->hasStatus && !S_ISCHR(self->status.st_mode) ? False : FileIO_isatty(self); }
DEF(FileIO, __getstate__)(JSValue self) { return typeError("cannot pickle '%.100s' instances", typeOf(self)->shortName()); }
MEMBER(FileIO, _finalizing, isFinalizing, Writable)
GETTER(FileIO, closed)(PyFileIO* self) { return pyBool(self->file < 0); }
GETTER(FileIO, closefd)(PyFileIO* self) { return pyBool(self->closesFile); }
GETTER(FileIO, mode)(PyFileIO* self) { return newStr(self->mode()); }
GETTER(FileIO, _blksize)(PyFileIO* self) { return pyInt(self->hasStatus && self->status.st_blksize > 1 ? self->status.st_blksize : DEFAULT_BUFFER_SIZE); }


// Buffered streams

static Size toOffset(JSValue value) { return int64IfFits(TRY(toIndex(value))) ?: valueError("cannot fit '%.200s' into an offset-sized integer", value); }
struct PyBuffered : PyObject {
    PY_CELL(PyBuffered, PyObject)
    PY_FIELDS(JSValue, raw, Unowned<PyFileIO*>, file, PyBytes*, storage) // `file` is the raw stream, if neither type is a subclass.
    static constexpr bool visitsProperties = true;
    void visitMoreReferences(ReferenceVisitor& visitor) { visitor.properties(this); }
    bool needsFinalizing() { return file ? file->file >= 0 : isReady || !typeOf(this)->spec; }
    bool check() { return isReady || (isDetached ? valueError("raw stream has been detached") : uninitialized()); }
    Truth isClosed() { return wasClosed || file ? wasClosed || file->file < 0 : check() ? TIDY(isTrue(getAttr(raw, ID(closed)))) : std::nullopt; }
    bool checkOpen(const char* operation) { return check() && (!TRY(isClosed()) || readAhead() || valueError("%s of closed file", operation)); }
    JSValue forward(JSString* method) { return check() ? callMethod(raw, method) : JSValue(); }
    bool enter()
    {
        if (lock.isOwned())
            return runtimeError("reentrant call inside %R", this);
        if (!*lock.lock(rt().isFinalizing ? 1'000'000'000 : -1, Mutex::UntilReleased))
            fatalError(*utf8(format("_enter_buffered_busy: could not acquire lock for %A at interpreter shutdown, possibly due to daemon threads", this)));
        return true;
    }
#define ENTER(self) TRY(self->enter()); auto leave = makeScopeExit([&] { self->lock.tryUnlock(); })
    uint8_t* buffer() { return (storage ?: (storage = newBytes(size)))->data(); }
    ssize readAhead() { return readEnd != -1 ? readEnd - position : 0; }
    ssize rawOffset() { return (readEnd != -1 || writeEnd != -1) && rawPosition >= 0 ? rawPosition - position : 0; }
    Bytes take(ssize count) { return count ? Bytes { buffer() + std::exchange(position, position + count), static_cast<size_t>(count) } : Bytes { }; }
    void moveTo(ssize newPosition)
    {
        position = newPosition;
        readEnd = readEnd == -1 ? -1 : std::max(readEnd, position);
    }
    Size didSeek(JSValue result)
    {
        ssize offset = TRY(toOffset(TRY(result)));
        return offset < 0 ? raise(ty().OSError, "Raw stream returned invalid position %zd", offset) : Size(absolutePosition = offset);
    }
    Size rawTell() { return didSeek(forward(ID(tell))); }
    Size rawSeek(ssize target, int whence) { return didSeek(callMethod(raw, ID(seek), pyInt(target), pyInt(whence))); }
    Size rawTransfer(JSCell* owner, const uint8_t* start, ssize length, bool isWrite)
    {
        JSString* method = isWrite ? ID(write) : ID(readinto);
        std::span data(const_cast<uint8_t*>(start), length);
        ssize count;
        if (usesOwnMethod(raw, PyFileIO::info(), method))
            count = TRY(isWrite ? TRY(as<PyFileIO>(raw)->checkWritable()), as<PyFileIO>(raw)->write(data) : (TRY(as<PyFileIO>(raw)->checkReadable()), as<PyFileIO>(raw)->read(data)));
        else {
            JSValue view = newMemoryView(owner, data.data(), length, isWrite);
            Size result = toSize(TRY_OR(return wouldBlock, unlessNone(TRY(afterUsing(view, retrying([&] { return errno = 0, callMethod(raw, method, view); }))))), ty().ValueError);
            if (!result && !isWrite)
                return raiseFromCause(ty().OSError, "raw readinto() failed");
            if (!isValidIndex(count = result.value_or(-1), length + 1))
                return clearError(), raise(ty().OSError, "raw %U() returned invalid length %zd (should have been between 0 and %zd)", method, count, length);
        }
        absolutePosition += count > 0 && absolutePosition != -1 ? count : 0;
        return count;
    }
    Size fill()
    {
        ssize start = std::max<ssize>(readEnd, 0);
        uint8_t* destination = buffer() + start;
        ssize count = TRY(rawTransfer(storage, destination, size - start, false));
        if (count > 0)
            readEnd = rawPosition = start + count;
        return count;
    }
    static Failure blockingError(ssize written)
    {
        clearError();
        return raiseObject(ty().BlockingIOError, tupleOf(pyInt(errno), STR("write could not complete without blocking"), pyInt(written)));
    }
    bool flushWrites()
    {
        if (ssize rewind = rawOffset() + position - writePosition; writePosition < writeEnd && rewind) {
            TRY(rawSeek(-rewind, SEEK_CUR));
            rawPosition -= rewind;
        }
        while (writePosition < writeEnd) {
            ssize count = TRY(rawTransfer(storage, buffer() + writePosition, writeEnd - writePosition, true));
            if (count == wouldBlock)
                return blockingError(0);
            rawPosition = writePosition += count;
            TRY(checkSignals());
        }
        writePosition = 0;
        return writeEnd = -1;
    }
    bool flushAndRewind()
    {
        TRY(flushWrites());
        bool success = !isReadable || rawSeek(-rawOffset(), SEEK_CUR);
        readEnd = -1;
        return success;
    }
    bool prepareToRead() { return (!isWritable || flushAndRewind()) && (readEnd = -1); }
    bool initialize(JSValue stream, ssize bufferSize, bool reads, bool writes);
    JSValue readAll();
    JSValue readInto(Buffer&, bool once);
    JSValue write(JSCell* owner, Bytes);

    RecursiveMutex lock;
    ssize size { 0 };
    ssize absolutePosition { 0 };
    ssize position { 0 };
    ssize rawPosition { 0 };
    ssize readEnd { -1 };
    ssize writePosition { 0 };
    ssize writeEnd { -1 };
    bool isReady { false };
    bool isDetached { false };
    bool isReadable { false };
    bool isWritable { false };
    bool isFinalizing { false };
    bool wasClosed { true };
};

// It has to be flushed while they are open.
static void watchBefore(JSCell* wrapper, JSValue stream)
{
    for (watch(wrapper); stream && isCounting(stream) && typeOf(stream)->spec; stream = underlyingStream(stream))
        watch(stream.asCell());
}
bool PyBuffered::initialize(JSValue stream, ssize bufferSize, bool reads, bool writes)
{
    isReady = isDetached = false;
    TRY((!reads || !writes || SUCCEEDS(require(stream, ID(seekable)))) && (!reads || SUCCEEDS(require(stream, ID(readable)))) && (!writes || SUCCEEDS(require(stream, ID(writable)))));
    raw = stream;
    isReadable = reads;
    isWritable = writes;
    if ((size = bufferSize) <= 0)
        return valueError("buffer size must be strictly positive");
    storage = size > DEFAULT_BUFFER_SIZE ? TRY(newBytes(size)) : nullptr;
    lock = { };
    file = typeOf(this)->spec && isExactly(stream, TYPE(FileIO)) ? as<PyFileIO>(stream) : nullptr;
    if (file)
        file->isSeekable = (absolutePosition = lseek(file->file, 0, SEEK_CUR)) >= 0;
    else if (!didSeek(callMethod(raw, ID(tell))))
        clearError();
    position = writePosition = wasClosed = false;
    return watchBefore(this, raw), isReady = readEnd = writeEnd = -1;
}

JSValue PyBuffered::readAll()
{
    BytesBuilder result;
    result.append(take(readAhead()));
    TRY(prepareToRead());
    JSValue readAll = TRY(getOptionalAttr(raw, ID(readall)));
    for (PoolMark mark;; mark.reset()) {
        JSValue data = TRY(readAll ? Py::call(readAll) : callMethod(raw, ID(read)));
        Bytes bytes = isNone(data) ? Bytes { } : TRY(expectBytes(data, ty().TypeError, readAll ? "readall() should return bytes" : "read() should return bytes"))->span();
        if (!result.size() && (readAll || bytes.empty()))
            return data;
        result.append(bytes);
        if (readAll || bytes.empty())
            return result.finish();
        absolutePosition += absolutePosition != -1 ? bytes.size() : 0;
    }
}

JSValue PyBuffered::readInto(Buffer& target, bool once)
{
    TRY(checkOpen("readinto"));
    bool hadData = readAhead();
    ssize written = std::ranges::copy(take(std::min(readAhead(), target.length)), target.data).out - target.data;
    if (hadData && written == target.length)
        return pyInt(written);
    ENTER(this);
    TRY(prepareToRead());
    position = 0;
    for (ssize remaining; (remaining = target.length - written);) {
        ssize count = remaining > size ? TRY(rawTransfer(target.storage ?: target.object.asCell(), target.data + written, remaining, false)) : once && written ? 0 : TRY(fill());
        if (count <= 0)
            return countOrNone(written ?: count);
        if (remaining <= size)
            std::ranges::copy(take(count = std::min(count, remaining)), target.data + written);
        written += count;
        if (remaining > size && once)
            break;
    }
    return pyInt(written);
}

JSValue PyBuffered::write(JSCell* owner, Bytes data)
{
    TRY(check());
    ENTER(this);
    if (TRY(isClosed()))
        return valueError("write to closed file");
    ssize length = data.size();
    if (readEnd == -1 && writeEnd == -1)
        position = rawPosition = 0;
    if (length <= size - position && length < size) {
        memcpy(buffer() + position, data.data(), length);
        writePosition = writeEnd == -1 ? position : std::min(writePosition, position);
        moveTo(position + length);
        writeEnd = std::max(writeEnd, position);
        return pyInt(length);
    }
    if (!flushWrites()) {
        TRY(swallow(ty().BlockingIOError));
        readEnd = -1;
        memmove(buffer(), buffer() + writePosition, writeEnd -= writePosition);
        rawPosition -= writePosition;
        ssize count = std::min(length, size - writeEnd);
        memcpy(buffer() + writeEnd, data.data(), count);
        writeEnd += count;
        position += count - std::exchange(writePosition, 0);
        return count == length ? pyInt(length) : blockingError(count);
    }
    if (ssize offset = rawOffset()) {
        TRY(rawSeek(-offset, SEEK_CUR));
        rawPosition -= offset;
    }
    ssize written = 0;
    for (ssize count; length - written >= size && (count = TRY(rawTransfer(owner, data.data() + written, length - written, true))) != wouldBlock;) {
        written += count;
        TRY(checkSignals());
    }
    readEnd = -1;
    memcpy(buffer(), data.data() + written, position = writeEnd = std::min(length - written, size));
    writePosition = rawPosition = 0;
    return written + writeEnd == length ? pyInt(length) : blockingError(written + writeEnd);
}

PY_TYPE(BufferedRandom, "_io.BufferedRandom", PyBuffered, BufferedIOBase)
PY_TYPE(BufferedReader, "_io.BufferedReader", PyBuffered, BufferedIOBase)
PY_TYPE(BufferedWriter, "_io.BufferedWriter", PyBuffered, BufferedIOBase)
INIT(BufferedRandom)(PyBuffered* self, JSValue raw, ssize size) { return self->initialize(raw, size, true, true); }
INIT(BufferedReader)(PyBuffered* self, JSValue raw, ssize size) { return self->initialize(raw, size, true, false); }
INIT(BufferedWriter)(PyBuffered* self, JSValue raw, ssize size) { return self->initialize(raw, size, false, true); }
DEF(BufferedRandom, __sizeof__)(PyBuffered* self) { return pyInt(typeOf(self)->basicSize + (self->wasClosed ? 0 : self->size)); }
DEF(BufferedRandom, _dealloc_warn)(PyBuffered* self, JSValue source)
{
    if (self->isReady && !callMethod(self->raw, ID(_dealloc_warn), source))
        clearError();
    return None;
}
DEF(BufferedRandom, close)(PyBuffered* self)
{
    TRY(self->check());
    {
        ENTER(self);
        if (TRY(self->isClosed()))
            return None;
        if (self->isFinalizing)
            BufferedRandom__dealloc_warn(self, self);
    }
    flush(self);
    PyException* error = takeError();
    ENTER(self);
    JSValue result = self->forward(ID(close));
    self->storage.clear();
    self->wasClosed = true;
    self->readEnd = self->writeEnd = -1;
    return orChain(error, result);
}
DEF(BufferedRandom, detach)(PyBuffered* self)
{
    TRY(self->check() && flush(self) && self->check());
    self->isReady = !(self->isDetached = true);
    return self->raw.take();
}
DEF(BufferedRandom, seekable)(PyBuffered* self) { return self->forward(ID(seekable)); }
DEF(BufferedRandom, readable)(PyBuffered* self) { return self->forward(ID(readable)); }
DEF(BufferedRandom, writable)(PyBuffered* self) { return self->forward(ID(writable)); }
DEF(BufferedRandom, fileno)(PyBuffered* self) { return self->forward(ID(fileno)); }
DEF(BufferedRandom, isatty)(PyBuffered* self) { return self->forward(ID(isatty)); }
DEF(BufferedReader, flush)(PyBuffered* self) { return self->forward(ID(flush)); }
GETTER(BufferedRandom, closed)(PyBuffered* self) { return self->check() ? getAttr(self->raw, ID(closed)) : JSValue(); }
GETTER(BufferedRandom, name)(PyBuffered* self) { return self->check() ? getAttr(self->raw, ID(name)) : JSValue(); }
GETTER(BufferedRandom, mode)(PyBuffered* self) { return self->check() ? getAttr(self->raw, ID(mode)) : JSValue(); }
DEF(BufferedRandom, flush)(PyBuffered* self)
{
    TRY(self->checkOpen("flush"));
    ENTER(self);
    return noneIf(self->flushAndRewind());
}
DEF(BufferedRandom, peek)(PyBuffered* self, ssize)
{
    TRY(self->checkOpen("peek"));
    ENTER(self);
    if (self->isWritable || !self->readAhead()) {
        TRY(self->prepareToRead() && self->fill());
        self->position = 0;
    }
    return newBytes(Bytes(self->buffer() + self->position, self->readAhead()));
}
DEF(BufferedRandom, read)(PyBuffered* self, SizeOrNone count)
{
    TRY(self->check() && (count >= -1 || valueError("read length must be non-negative or -1")) && self->checkOpen("read"));
    if (count != -1 && count <= self->readAhead())
        return newBytes(self->take(count));
    ENTER(self);
    if (count <= self->readAhead())
        return count == -1 ? self->readAll() : newBytes(self->take(count));
    PyBytes* result = TRY(newBytes(count));
    ssize written = std::ranges::copy(self->take(self->readAhead()), result->data()).out - result->data();
    TRY(self->prepareToRead());
    for (ssize got; count - written >= self->size; written += got) {
        if ((got = TRY(self->rawTransfer(result, result->data() + written, (count - written) / self->size * self->size, false))) <= 0)
            return got && !written ? None : result->shrink(written);
    }
    self->position = self->rawPosition = self->readEnd = 0;
    for (ssize got; written < count; written += got) {
        if ((got = TRY(self->fill())) <= 0)
            return got && !written ? None : result->shrink(written);
        std::ranges::copy(self->take(got = std::min(got, count - written)), result->data() + written);
    }
    return result;
}
DEF(BufferedRandom, read1)(PyBuffered* self, ssize count)
{
    TRY(self->checkOpen("read"));
    if (!(count = count < 0 ? self->size : count) || self->readAhead())
        return newBytes(self->take(std::min(count, self->readAhead())));
    ENTER(self);
    PyBytes* result = TRY(self->prepareToRead() ? newBytes(count) : nullptr);
    return result->shrink(std::max<ssize>(TRY(self->rawTransfer(result, result->data(), count, false)), 0));
}
DEF(BufferedRandom, readinto)(PyBuffered* self, WritableBuffer& buffer) { return self->readInto(buffer, false); }
DEF(BufferedRandom, readinto1)(PyBuffered* self, WritableBuffer& buffer) { return self->readInto(buffer, true); }
DEF(BufferedRandom, readline)(PyBuffered* self, SizeOrNone limit)
{
    TRY(self->checkOpen("readline"));
    BytesBuilder line;
    auto takeLine = [&] {
        line.append(self->take(lineLength(atMost(Bytes(self->buffer() + self->position, self->readAhead()), limit - line.size()))));
        return line.size() == limit || textOf(line.span()).ends_with('\n');
    };
    if (takeLine())
        return line.finish();
    ENTER(self);
    TRY(self->prepareToRead());
    while (TRY(self->fill()) > 0 && (self->position = 0, !takeLine()))
        self->readEnd = -1;
    return line.finish();
}
DEF(BufferedRandom, tell)(PyBuffered* self) { return pyInt(std::max<ssize>(TRY(self->rawTell()) - self->rawOffset(), 0)); }
DEF(BufferedRandom, seek)(PyBuffered* self, JSValue position, int whence)
{
    TRY(self->check() && (isValidIndex(whence, 5) || valueError("whence value %d unsupported", whence)) && self->checkOpen("seek") && require(self->raw, ID(seekable)));
    ssize target = TRY(toOffset(position));
    if (ssize available = self->readAhead(); whence < 2 && available > 0) {
        ssize current = self->absolutePosition != -1 ? self->absolutePosition : TRY(self->rawTell());
        if (ssize offset = whence ? target : target - (current - self->rawOffset()); offset >= -self->position && offset <= available) {
            self->position += offset;
            return pyInt(std::max<ssize>(current - available + offset, 0));
        }
    }
    ENTER(self);
    TRY(self->flushWrites());
    ssize result = TRY(self->rawSeek(target - (whence == 1 ? self->rawOffset() : 0), whence));
    self->rawPosition = self->readEnd = -1;
    return pyInt(result);
}
DEF(BufferedRandom, truncate)(PyBuffered* self, JSValue position)
{
    TRY(self->checkOpen("truncate") && (self->isWritable || unsupported("truncate")));
    ENTER(self);
    JSValue result = TRY(self->flushAndRewind() ? callMethod(self->raw, ID(truncate), position) : JSValue());
    if (!self->rawTell())
        clearError();
    return result;
}
DEF(BufferedRandom, write)(PyBuffered* self, Buffer& data) { return self->write(data.storage ?: data.object.asCell(), data.span()); }
SLOT(BufferedRandom, tp_iternext)(PyBuffered* self)
{
    TRY(self->check());
    PyBytes* line = TRY(expectBytes(typeOf(self)->spec ? BufferedRandom_readline(self, -1) : callMethod(self, ID(readline)), ty().OSError, "readline() should have returned a bytes object, not '%.200s'"));
    return line->size() ? line : nullptr;
}
SLOT(BufferedRandom, tp_repr)(JSValue self) { return reprWithName(self, [&](JSValue name) { return format(name ? "<%s name=%R>" : "<%s>", self, name); }); }
MEMBER(BufferedRandom, raw, raw)
MEMBER(BufferedRandom, _finalizing, isFinalizing, Writable)
ALIAS(BufferedRandom, __getstate__, FileIO, __getstate__)
ALIAS(BufferedReader, __getstate__, FileIO, __getstate__)
ALIAS(BufferedWriter, __getstate__, FileIO, __getstate__)
SHARE(BufferedReader, BufferedRandom, ALL_SLOTS, detach, close, seekable, readable, fileno, isatty, _dealloc_warn, read, peek, read1, readinto, readinto1, readline, seek, tell, truncate, __sizeof__, raw, _finalizing, closed, name, mode)
SHARE(BufferedWriter, BufferedRandom, tp_repr, close, detach, seekable, writable, fileno, isatty, _dealloc_warn, write, truncate, flush, seek, tell, __sizeof__, raw, _finalizing, closed, name, mode)

struct PyBufferedPair : PyObject {
    PY_CELL(PyBufferedPair, PyObject)
    PY_FIELDS(JSValue, reader, JSValue, writer)
    static constexpr bool visitsProperties = true;
    void visitMoreReferences(ReferenceVisitor& visitor) { visitor.properties(this); }
};
PY_TYPE(BufferedRWPair, "_io.BufferedRWPair", PyBufferedPair, BufferedIOBase)
INIT(BufferedRWPair)(PyBufferedPair* self, JSValue reader, JSValue writer, ssize size)
{
    TRY_KEEPING(SUCCEEDS(require(reader, ID(readable))) && SUCCEEDS(require(writer, ID(writable))) && (reader = call(TYPE(BufferedReader), reader, pyInt(size))));
    self->writer = OWN(TRY(call(TYPE(BufferedWriter), writer, pyInt(size))));
    return !!(self->reader = reader);
}
static JSValue forward(JSValue stream, JSString* method, const Args& args = { }) { return stream ? applyMethod(stream, method, args) : uninitialized(); }
DEF(BufferedRWPair, read, "(*args, /)")(PyBufferedPair* self, const Args& args) { return forward(self->reader, ID(read), args); }
DEF(BufferedRWPair, peek, "(*args, /)")(PyBufferedPair* self, const Args& args) { return forward(self->reader, ID(peek), args); }
DEF(BufferedRWPair, read1, "(*args, /)")(PyBufferedPair* self, const Args& args) { return forward(self->reader, ID(read1), args); }
DEF(BufferedRWPair, readinto, "(*args, /)")(PyBufferedPair* self, const Args& args) { return forward(self->reader, ID(readinto), args); }
DEF(BufferedRWPair, readinto1, "(*args, /)")(PyBufferedPair* self, const Args& args) { return forward(self->reader, ID(readinto1), args); }
DEF(BufferedRWPair, write, "(*args, /)")(PyBufferedPair* self, const Args& args) { return forward(self->writer, ID(write), args); }
DEF(BufferedRWPair, flush)(PyBufferedPair* self) { return forward(self->writer, ID(flush)); }
DEF(BufferedRWPair, readable)(PyBufferedPair* self) { return forward(self->reader, ID(readable)); }
DEF(BufferedRWPair, writable)(PyBufferedPair* self) { return forward(self->writer, ID(writable)); }
DEF(BufferedRWPair, close)(PyBufferedPair* self)
{
    SUCCEEDS(forward(self->writer, ID(close)));
    PyException* error = takeError();
    return orChain(error, forward(self->reader, ID(close)));
}
DEF(BufferedRWPair, isatty)(PyBufferedPair* self)
{
    JSValue result = forward(self->writer, ID(isatty));
    return result != False ? result : forward(self->reader, ID(isatty));
}
GETTER(BufferedRWPair, closed)(PyBufferedPair* self) { return self->writer ? getAttr(self->writer, ID(closed)) : runtimeError("the BufferedRWPair object is being garbage-collected"); }

// In-memory streams

static bool mayHideMethods(JSObject* stream)
{
    bool result = false;
    stream->structure()->forEachPropertyConcurrently([&](const auto& entry) { return !(result = !equal(entry.key(), "name"_s) && !equal(entry.key(), "mode"_s)); });
    return result;
}
static JSValue copyOfDict(JSObject* self) { return dictIfAny(self) ? instanceDict(self)->copy() : None; }
static JSValue restorePositionAndDict(JSObject* self, ssize& position, const JSValue* state, const char* badPosition, const char* badDict)
{
    ssize value = TRY(isInt(state[0]) ? intToSize(state[0]) : typeError(badPosition, state[0]));
    TRY(value >= 0 || valueError("position value cannot be negative"));
    position = value;
    return noneIf(isNone(state[1]) || (!isDict(state[1]) ? typeError(badDict, state[1]) : isNone(copyOfDict(self)) ? setInstanceDict(self, asDict(state[1])), true : instanceDict(self)->merge(state[1])));
}

struct PyBytesIO : PyObject {
    PY_CELL(PyBytesIO, PyObject)
    PY_FIELDS(PyBytes*, storage) // Null once closed.
    PyBytesIO(VM& vm, Structure* structure) : Base(vm, structure) { storage = emptyBytes(); }
    bool needsFinalizing() { return exports || !typeOf(this)->spec || mayHideMethods(this); }
    uint64_t birth { rt().birthCount++ };
    void clearBeforeWeakRefs() { }
    bool checkOpen() { return storage || closedError(); }
    bool canResize() { return holdsWithoutLoans([&, old = storage.get()] { return !exports && storage == old; }) || bufferError("Existing exports of data: object cannot be re-sized"); }
    Bytes rest(ssize limit) { return position < size ? atMost(storage->span().subspan(position, size - position), limit) : Bytes { }; }
    bool reallocate(ssize capacity)
    {
        storage = TRY(mayAllocate(capacity) ? replacementFor(isShared ? nullptr : storage.get(), storage->span().first(size), capacity) : nullptr);
        return !(isShared = false);
    }
    PyBytes* read(ssize count)
    {
        Bytes data = rest(count);
        position += count;
        return count > 1 && count == storage->size() && !exports && (isShared = true) ? storage.get() : newBytes(data);
    }
    Size write(JSValue value)
    {
        Buffer data;
        TRY(data.acquire(value, PyBUF_CONTIG_RO) && checkOpen() && canResize());
        ssize end;
        if (!data.length || __builtin_add_overflow(position, data.length, &end))
            return data.length ? overflowError("new buffer size too large") : Size(0);
        TRY(end > storage->size() ? reallocate(std::max(end, storage->size() + storage->size() / 2 + 32 * !!size)) : !isShared || reallocate(std::max(end, size)));
        memset(storage->data() + size, 0, std::max<ssize>(position - size, 0));
        memcpy(storage->data() + position, data.data, data.length);
        size = std::max(size, position = end);
        return data.length;
    }
    ssize position { 0 };
    ssize size { 0 };
    ssize exports { 0 };
    bool isShared { true };
};
PY_TYPE(BytesIO, "_io.BytesIO", PyBytesIO, BufferedIOBase)
PY_TYPE(BytesIOBuffer, "_io._BytesIOBuffer", PyBox, object)
INIT(BytesIO)(PyBytesIO* self, JSValue initial = None)
{
    TRY(self->canResize());
    self->size = self->position = 0;
    if (isExactBytes(initial)) {
        self->size = (self->storage = asBytesObject(initial))->size();
        return self->isShared = true;
    }
    return isNone(initial) || (self->write(initial) && !(self->position = 0));
}
GETTER(BytesIO, closed)(PyBytesIO* self) { return pyBool(!self->storage); }
DEF(BytesIO, readable)(PyBytesIO* self) { return self->checkOpen() ? True : JSValue(); }
ALIAS(BytesIO, writable, BytesIO, readable)
ALIAS(BytesIO, seekable, BytesIO, readable)
DEF(BytesIO, flush)(PyBytesIO* self) { return noneIf(self->checkOpen()); }
DEF(BytesIO, isatty)(PyBytesIO* self) { return self->checkOpen() ? False : JSValue(); }
DEF(BytesIO, tell)(PyBytesIO* self) { return self->checkOpen() ? pyInt(self->position) : JSValue(); }
DEF(BytesIO, getbuffer)(PyBytesIO* self) { return self->checkOpen() ? newMemoryView(boxUnless(false, TYPE(BytesIOBuffer), self)) : JSValue(); }
DEF(BytesIO, getvalue)(PyBytesIO* self)
{
    TRY(self->checkOpen() && (self->exports || self->size == self->storage->size() || self->reallocate(self->size)));
    SetForScope fromStart(self->position, 0);
    return self->read(self->size);
}
DEF(BytesIO, read)(PyBytesIO* self, SizeOrNone size) { return self->checkOpen() ? self->read(self->rest(size).size()) : nullptr; }
ALIAS(BytesIO, read1, BytesIO, read)
DEF(BytesIO, readline)(PyBytesIO* self, SizeOrNone size) { return self->checkOpen() ? self->read(lineLength(self->rest(size))) : nullptr; }
SLOT(BytesIO, tp_iternext)(PyBytesIO* self) { return self->checkOpen() && self->position < self->size ? BytesIO_readline(self, -1) : JSValue(); }
DEF(BytesIO, readlines)(PyBytesIO* self, JSValue hint)
{
    TRY(self->checkOpen());
    ssize limit = isNone(hint) ? -1 : TRY(isInt(hint) ? intToSize(hint) : typeError("integer argument expected, got '%s'", hint));
    PyList* result = newList();
    for (ssize start = self->position; self->position < self->size && (limit <= 0 || self->position - start < limit);)
        result->append(BytesIO_readline(self, -1));
    return result;
}
DEF(BytesIO, readinto)(PyBytesIO* self, WritableBuffer& buffer)
{
    TRY(self->checkOpen());
    Bytes data = self->rest(buffer.length);
    memmove(buffer.data, data.data(), data.size());
    self->position += data.size();
    return pyInt(data.size());
}
DEF(BytesIO, truncate)(PyBytesIO* self, JSValue value)
{
    TRY(self->checkOpen() && self->canResize());
    ssize size = isNone(value) ? self->position : TRY(toInt64(value));
    TRY(size < 0 ? valueError("negative size value %zd", size) : self->checkOpen() && self->canResize());
    TRY(size >= std::min(self->size, self->storage->size() / 2) || self->reallocate(size));
    return self->size = std::min(self->size, size), pyInt(size);
}
DEF(BytesIO, seek)(PyBytesIO* self, ssize position, int whence)
{
    TRY(self->checkOpen());
    if (whence ? !isValidIndex(whence, 3) : position < 0)
        return whence ? valueError("invalid whence (%i, should be 0, 1 or 2)", whence) : valueError("negative seek value %zd", position);
    return __builtin_add_overflow(position, !whence ? 0 : whence == 1 ? self->position : self->size, &position) ? overflowError("new position too large") : pyInt(self->position = std::max<ssize>(position, 0));
}
DEF(BytesIO, write)(PyBytesIO* self, JSValue data) { return pyInt(self->write(data)); }
DEF(BytesIO, writelines)(PyBytesIO* self, JSValue lines)
{
    TRY(self->checkOpen());
    FOR_EACH(line, lines)
        TRY(self->write(line));
    return None;
}
DEF(BytesIO, close)(PyBytesIO* self) { return noneIf(self->canResize() && !(self->storage = nullptr)); }
DEF(BytesIO, __getstate__)(PyBytesIO* self) { return tupleOf(TRY(BytesIO_getvalue(self)), pyInt(self->position), copyOfDict(self)); }
DEF(BytesIO, __setstate__)(PyBytesIO* self, JSValue state)
{
    if (!isTuple(state) || asTuple(state)->size() < 3)
        return typeError("%.200s.__setstate__ argument should be 3-tuple, got %.200s", self, state);
    TRY(self->canResize() && !(self->size = self->position = 0) && self->write(asTuple(state)->at(0)));
    return restorePositionAndDict(self, self->position, asTuple(state)->data() + 1, "second item of state must be an integer, not %.200s", "third item of state should be a dict, got a %.200s");
}
DEF(BytesIO, __sizeof__)(PyBytesIO* self) { return pyInt(typeOf(self)->basicSize + (self->storage && self->storage->size() && (!self->isShared || referenceCount(self->storage.get()) == 1) ? TRY(sizeOf(self->storage)) : 0)); }
SLOT(BytesIOBuffer, bf_getbuffer)(PyBox* self, Buffer& buffer, int flags)
{
    auto* source = as<PyBytesIO>(self->value);
    TRY(source->checkOpen() && (!source->isShared || source->reallocate(source->size)) && buffer.fill(self, source->storage->data(), source->size, false, flags));
    buffer.storage = source->storage;
    return source->needsFinalizing() ? void() : watch(source), ++source->exports;
}
SLOT(BytesIOBuffer, bf_releasebuffer)(PyBox* self, Buffer&) { --as<PyBytesIO>(self->value)->exports; }

// Text

static JSString* expectDecoded(JSValue value) { return isStr(TRY(value)) ? asStr(value) : typeError("decoder should return a string result, not '%.200s'", value); }
static PyTuple* stateOf(JSValue decoder, bool expectsBytes = true)
{
    JSValue state = TRY(callMethod(decoder, ID(getstate)));
    if (!isTuple(state) || asTuple(state)->size() != 2 || (!expectsBytes && !hasIndex(asTuple(state)->at(1))))
        return typeError("illegal decoder state");
    return !expectsBytes || expectBytes(asTuple(state)->at(0), ty().TypeError, "illegal decoder state: the first item should be a bytes object, not '%.200s'") ? asTuple(state) : nullptr;
}

struct PyNewlineDecoder : PyObject {
    PY_CELL(PyNewlineDecoder, PyObject)
    PY_FIELDS(JSValue, decoder, JSValue, errors)
    bool check() { return decoder || valueError("IncrementalNewlineDecoder.__init__() not called"); }
    bool translates { false };
    bool hasPendingReturn { false };
    uint8_t seen { 0 }; // \r, \n, \r\n
};
PY_TYPE(NewlineDecoder, "_io.IncrementalNewlineDecoder", PyNewlineDecoder, object)
INIT(NewlineDecoder)(PyNewlineDecoder* self, JSValue decoder, bool translates, JSValue errors)
{
    self->errors = errors, self->decoder = decoder;
    self->translates = translates;
    return !(self->seen = self->hasPendingReturn = false);
}
DEF(NewlineDecoder, decode)(PyNewlineDecoder* self, JSValue input, bool isFinal)
{
    TRY(self->check());
    JSString* output = TRY(expectDecoded(input = isNone(self->decoder) ? input : callMethod(self->decoder, ID(decode), input, pyBool(isFinal))));
    if ((isFinal || output->length()) && std::exchange(self->hasPendingReturn, false))
        output = concat(STR("\r"), output);
    if (!isFinal && view(output).endsWith('\r') && (self->hasPendingReturn = true))
        output = jsSubstring(global(), output, 0, output->length() - 1);
    StringView text = view(output);
    if (!text.contains('\r')) {
        self->seen |= self->seen & 2 || text.contains('\n') ? 2 : 0;
        return output == asStr(input) ? input : output;
    }
    for (unsigned i = 0; i < text.length(); ++i)
        self->seen |= text[i] == '\n' ? 2 : text[i] != '\r' ? 0 : i + 1 < text.length() && text[i + 1] == '\n' && ++i ? 4 : 1;
    return self->translates ? replace(replace(output, STR("\r\n"), STR("\n")), STR("\r"), STR("\n")) : output == asStr(input) ? input : output;
}
static std::optional<uint64_t> flagsIn(PyTuple* state)
{
    uint64_t result;
    TRY(TRY(toNativeBytes(state->at(1), reinterpret_cast<uint8_t*>(&result), 8, 3 | 4 | 16)) <= 8 || deprecationWarning("integer value out of range"));
    return result;
}
DEF(NewlineDecoder, getstate)(PyNewlineDecoder* self)
{
    TRY(self->check());
    PyTuple* state = isNone(self->decoder) ? tupleOf(emptyBytes(), pyInt(0)) : TRY(stateOf(self->decoder, false));
    return tupleOf(state->at(0), pyInt(TRY(flagsIn(state)) << 1 | self->hasPendingReturn));
}
DEF(NewlineDecoder, setstate)(PyNewlineDecoder* self, JSValue state)
{
    TRY(self->check());
    if (!isTuple(state) || asTuple(state)->size() != 2 || !hasIndex(asTuple(state)->at(1)))
        return typeError(isTuple(state) ? "setstate(): illegal state argument" : "state argument must be a tuple");
    uint64_t flags = TRY(flagsIn(asTuple(state)));
    self->hasPendingReturn = flags & 1;
    return isNone(self->decoder) ? None : callAttr(self->decoder, ID(setstate), tupleOf(asTuple(state)->at(0), pyInt(flags >> 1)));
}
DEF(NewlineDecoder, reset)(PyNewlineDecoder* self)
{
    TRY(self->check());
    self->seen = self->hasPendingReturn = false;
    return isNone(self->decoder) ? None : callMethod(self->decoder, ID(reset));
}
GETTER(NewlineDecoder, newlines)(PyNewlineDecoder* self)
{
    TRY(self->check());
    PyList* kinds = newList();
    for (auto [bit, text] : { std::pair { 1, STR("\r") }, { 2, STR("\n") }, { 4, STR("\r\n") } })
        TRY(!(self->seen & bit) || kinds->append(text));
    return kinds->size() > 1 ? kinds->toTuple() : kinds->size() ? kinds->at(0) : None;
}

struct PyTextStream : PyObject {
    PY_CELL(PyTextStream, PyObject)
    PY_FIELDS(JSString*, newline, JSValue, decoder)
    static constexpr bool visitsProperties = true;
    void visitMoreReferences(ReferenceVisitor& visitor) { visitor.properties(this); }
    static bool isValidNewline(const char* text) { return !text || !*text || !strcmp(text, "\n") || !strcmp(text, "\r") || !strcmp(text, "\r\n"); }
    void setNewline(JSValue text) { newline = isNone(text) ? nullptr : intern(utf8(text)->data()); }
    bool isUniversal() { return !newline || !newline->length(); }
    JSString* translateForWriting(JSString* text) { return isUniversal() || newline == STR("\n") ? text : replace(text, STR("\n"), newline); }
    JSString* decode(JSValue input, bool isFinal) { return expectDecoded(isExactly(decoder, TYPE(NewlineDecoder)) ? NewlineDecoder_decode(as<PyNewlineDecoder>(noted(decoder)), input, isFinal) : callMethod(decoder, ID(decode), input, pyBool(isFinal))); }
    // 0 if the line does not end.
    ssize lineLength(auto text)
    {
        if (!newline || newline->length() == 1)
            return WTF::find(text, static_cast<decltype(text)::value_type>(newline ? view(newline)[0] : '\n')) + 1;
        for (size_t i = 0; i < text.size(); ++i) {
            if (bool isPair = text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n'; isPair || (isUniversal() && (text[i] == '\r' || text[i] == '\n')))
                return i + 1 + isPair;
        }
        return 0;
    }
    JSValue nextLine(const auto& readLine)
    {
        JSValue line = TRY(typeOf(this)->spec ? readLine() : callMethod(this, ID(readline)));
        return !isStr(line) ? raise(ty().OSError, "readline() should have returned a str object, not '%.200s'", line) : asStr(line)->length() ? line : JSValue();
    }
    bool isReady { false };
};

struct PyStringIO : PyTextStream {
    PY_CELL(PyStringIO, PyTextStream)
    PY_FIELDS(JSString*, text, PyBytes*, characters) // A string until something else than appending changes it, then UTF-32.
    bool needsFinalizing() { return !typeOf(this)->spec || mayHideMethods(this); }
    uint64_t birth { rt().birthCount++ };
    void clearBeforeWeakRefs() { }
    bool checkNotClosed() { return !isClosed || valueError("I/O operation on closed file"); }
    bool check() { return isReady ? checkNotClosed() : uninitialized(); }
    char32_t* data() { return reinterpret_cast<char32_t*>(characters->data()); }
    auto visit(const auto& function) { return text ? Str(text.get()).visit(function) : function(std::span<const char32_t>(data(), size)); }
    void assign(JSString* value) { size = strLength(text = value), wasRead = false; }
    ssize available(ssize limit) { return std::min<size_t>(std::max<ssize>(size - position, 0), limit); }
    JSString* read(ssize count)
    {
        ssize start = std::exchange(position, position + count);
        wasRead = true;
        return !count ? emptyStr() : text ? Str(text.get()).substring(start, position) : newStr(std::span<const char32_t>(data() + start, count));
    }
    bool write(JSString* value)
    {
        value = TRY(translateForWriting(decoder ? TRY(decode(value, true)) : value));
        ssize end;
        if (__builtin_add_overflow(position, strLength(value), &end))
            return overflowError("new position too large");
        if (end > ssizeMax / 8)
            return end > ssizeMax / 2 - 2 ? overflowError("new buffer size too large") : memoryError();
        if (text && position == size && !wasRead)
            text = TRY(concat(text, value));
        else {
            if (text || end * 4 > characters->size()) {
                PyBytes* fresh = TRY(newBytes(std::max(end, size) * 6));
                visit([&](auto old) { std::ranges::copy(old, reinterpret_cast<char32_t*>(fresh->data())); });
                characters = fresh;
                text.clear();
            }
            std::fill_n(data() + size, position - size, 0);
            Str(value).visit([&](auto added) { std::ranges::copy(added, data() + position); });
        }
        size = std::max(size, position = end);
        return true;
    }
    ssize position { 0 };
    ssize size { 0 };
    bool wasRead { false };
    bool isClosed { false };
};
PY_TYPE(StringIO, "_io.StringIO", PyStringIO, TextIOBase)
INIT(StringIO)(PyStringIO* self, JSValue value, JSValue newline)
{
    if (!isNone(newline) && !(isStr(newline) && self->isValidNewline(TRY(utf8(newline)))))
        return isStr(newline) ? valueError("illegal newline value: %R", newline) : typeError("newline must be str or None, not %.200s", newline);
    if (!isNone(value) && !isStr(value))
        return typeError("initial_value must be str or None, not %.200s", value);
    self->setNewline(newline);
    self->decoder = self->isUniversal() ? call(TYPE(NewlineDecoder), None, pyBool(isNone(newline))) : JSValue();
    self->assign(emptyStr());
    self->position = 0;
    TRY(isNone(value) || self->write(asStr(value)));
    self->position = self->isClosed = false;
    return self->isReady = true;
}
DEF(StringIO, getvalue)(PyStringIO* self) { return !self->check() ? nullptr : self->text.get() ?: newStr(std::span<const char32_t>(self->data(), self->size)); }
DEF(StringIO, tell)(PyStringIO* self) { return self->check() ? pyInt(self->position) : JSValue(); }
DEF(StringIO, read)(PyStringIO* self, SizeOrNone size) { return self->check() ? self->read(self->available(size)) : nullptr; }
DEF(StringIO, readline)(PyStringIO* self, SizeOrNone limit)
{
    TRY(self->check());
    ssize count = TRY_OR(return emptyStr(), self->available(limit));
    return self->read(self->visit([&](auto text) { return self->lineLength(text.subspan(self->position, count)); }) ?: count);
}
SLOT(StringIO, tp_iternext)(PyStringIO* self) { return self->check() ? self->nextLine([&] { return StringIO_readline(self, -1); }) : JSValue(); }
DEF(StringIO, truncate)(PyStringIO* self, JSValue value)
{
    TRY(self->check());
    ssize size = isNone(value) ? self->position : TRY(toInt64(value));
    TRY(size >= 0 || valueError("negative pos value %zd", size));
    if (size < self->size && (self->text || !size))
        self->assign(size ? Str(self->text.get()).substring(0, size) : emptyStr());
    self->size = std::min(self->size, size);
    return pyInt(size);
}
DEF(StringIO, seek)(PyStringIO* self, ssize position, int whence)
{
    TRY(self->check());
    if (!isValidIndex(whence, 3) || (whence ? position : position < 0))
        return !whence ? valueError("Negative seek position %zd", position) : isValidIndex(whence, 3) ? raise(ty().OSError, "Can't do nonzero cur-relative seeks") : valueError("Invalid whence (%i, should be 0, 1 or 2)", whence);
    return pyInt(self->position = !whence ? position : whence == 1 ? self->position : self->size);
}
DEF(StringIO, write)(PyStringIO* self, JSValue text)
{
    if (self->isReady && !isStr(text))
        return typeError("string argument expected, got '%s'", text);
    return self->check() && (!asStr(text)->length() || self->write(asStr(text))) ? pyInt(strLength(asStr(text))) : JSValue();
}
DEF(StringIO, close)(PyStringIO* self)
{
    self->assign(emptyStr());
    self->characters.clear();
    return noneIf(self->isClosed = true);
}
DEF(StringIO, readable)(PyStringIO* self) { return self->check() ? True : JSValue(); }
ALIAS(StringIO, writable, StringIO, readable)
ALIAS(StringIO, seekable, StringIO, readable)
DEF(StringIO, __getstate__)(PyStringIO* self) { return tupleOf(TRY(StringIO_getvalue(self)), orNone(self->newline), pyInt(self->position), copyOfDict(self)); }
DEF(StringIO, __setstate__)(PyStringIO* self, JSValue state)
{
    TRY(self->checkNotClosed());
    if (!isTuple(state) || asTuple(state)->size() < 4)
        return typeError("%.200s.__setstate__ argument should be 4-tuple, got %.200s", self, state);
    TRY(StringIO___init__(self, asTuple(state)->at(0), asTuple(state)->at(1)));
    self->assign(asStr(unlessNone(asTuple(state)->at(0)) ?: emptyStr()));
    return restorePositionAndDict(self, self->position, asTuple(state)->data() + 2, "third item of state must be an integer, got %.200s", "fourth item of state should be a dict, got a %.200s");
}
GETTER(StringIO, closed)(PyStringIO* self) { return self->isReady ? pyBool(self->isClosed) : uninitialized(); }
GETTER(StringIO, line_buffering)(PyStringIO* self) { return self->check() ? False : JSValue(); }
GETTER(StringIO, newlines)(PyStringIO* self) { return !self->check() ? JSValue() : self->decoder ? getAttr(self->decoder, ID(newlines)) : None; }

struct Cookie {
    int64_t start { 0 };
    int decoderFlags { 0 };
    int bytesToFeed { 0 };
    int charactersToSkip { 0 };
    bool needsEOF { false };
    bool isStartOfStream() { return !start && !decoderFlags; }
    std::span<uint8_t> bytes() { return { reinterpret_cast<uint8_t*>(this), 21 }; }
};

struct PyTextIO : PyTextStream {
    PY_CELL(PyTextIO, PyTextStream)
    bool needsFinalizing() { return file ? file->file >= 0 : isReady || !typeOf(this)->spec; }
    PY_FIELDS(JSValue, buffer, JSValue, encoding, JSValue, encoder, JSValue, errors, PyFileIO*, file, PyBytes*, errorsText, JSString*, decoded, PyBytes*, pending, PyList*, pendingObjects, JSValue, snapshotFlags, PyBytes*, snapshotInput)
    JSValue attachedBuffer() { return noted(buffer.get()) ?: isReady ? valueError("underlying buffer has been detached") : uninitialized(); }
    bool checkAttached() { return isReady ? !!attachedBuffer() : uninitialized(); }
    bool checkOpen() { return checkAttached() && (file ? file->file >= 0 || closedError() : typeOf(this)->spec ? !TRY(isTrue(TRY(getAttr(attachedBuffer(), ID(closed))))) || closedError() : Py::checkOpen(this)); }
    bool checkSeekable() { return checkOpen() && (isSeekable || unsupported("underlying stream is not seekable")); }
    JSValue forward(JSString* method, const auto&... args) { return callMethod(attachedBuffer(), method, args...); }
    bool setCodec(JSValue newEncoding, JSValue newErrors, const ScopedLambda<void(JSValue)>& didFind = [](JSValue) { })
    {
        PoolScope poolScope;
        static constexpr const char* known[] = { "ascii", "iso8859-1", "utf-8", "utf-16-le", "utf-16", "utf-16-be", "utf-32-le", "utf-32", "utf-32-be" };
        if (equalStrings(asStr(newEncoding), "locale"))
            newEncoding = localeEncoding();
        CString name = TRY(utf8(newEncoding));
        PyBytes* text = TRY(encodeUTF8(newErrors));
        JSValue codec = TRY(lookupTextEncoding(name, nullptr));
        didFind(newEncoding);
        if (TRY(isTrue(forward(ID(readable))))) {
            TRY(!!(decoder = callMethod(codec, ID(incrementaldecoder), asStr(newErrors))));
            TRY(!isUniversal() || (decoder = Py::call(TYPE(NewlineDecoder), decoder, pyBool(!newline))));
        }
        if (TRY(isTrue(forward(ID(writable))))) {
            TRY(!!(encoder = callMethod(codec, ID(incrementalencoder), asStr(newErrors))));
            JSValue codecName = orNone(TRY(getOptionalAttr(codec, ID(name))));
            knownEncoding = std::ranges::find_if(known, [&](const char* name) { return isStr(codecName) && equalStrings(asStr(codecName), name); }) - known;
        }
        encoding = newEncoding;
        errors = newErrors;
        return !!(errorsText = text);
    }
    bool resetEncoder(bool atStart) { return !encoder || ((isAtStart = atStart) ? callMethod(encoder, ID(reset)) : callMethod(encoder, ID(setstate), pyInt(0))); }
    bool fixEncoderState() { return !isSeekable || !encoder || (isAtStart = TRY(equals(TRY(forward(ID(tell))), pyInt(0)))) || resetEncoder(false); }
    bool restoreDecoder(Cookie& cookie) { return !!(cookie.isStartOfStream() ? callMethod(decoder, ID(reset)) : callAttr(decoder, ID(setstate), tupleOf(emptyBytes(), pyInt(cookie.decoderFlags)))); }
    PyBytes* encode(JSValue text)
    {
        if (knownEncoding > 8)
            return expectBytes(callMethod(encoder, ID(encode), text), ty().TypeError, "encoder should return a bytes object, not '%.200s'");
        int byteOrder = knownEncoding % 3 - 1 ?: -!std::exchange(isAtStart, false);
        return knownEncoding < 3 ? std::array { encodeASCII, encodeLatin1, encodeUTF8 }[knownEncoding](text, errorsText->chars()) : (knownEncoding < 6 ? encodeUTF16 : encodeUTF32)(text, errorsText->chars(), byteOrder);
    }
    bool flushPending()
    {
        PoolScope poolScope;
        if (!pendingCount)
            return true;
        PyBytes* storage = pending.take();
        pendingObjects.clear();
        Bytes data = storage->span().first(std::exchange(pendingCount, 0));
        if (buffer && usesOwnMethod(buffer, PyBuffered::info(), ID(write)) && as<PyBuffered>(buffer)->file && as<PyBuffered>(buffer)->isWritable) {
            TRY(!!as<PyBuffered>(buffer)->write(storage, data));
            pending = pending || std::ssize(data) == storage->size() ? pending.get() : storage;
            return true;
        }
        return !!retrying([&, exact = std::ssize(data) == storage->size() ? storage : newBytes(data)] { return forward(ID(write), exact); });
    }
    void setDecoded(JSString* text) { decoded = text, decodedUsed = 0; }
    void forgetPosition() { setDecoded(nullptr), snapshotInput.clear(); }
    JSString* takeDecoded(ssize limit)
    {
        Str text(decoded.get() ?: emptyStr());
        ssize start = decodedUsed;
        return text.substring(start, decodedUsed += std::min<size_t>(text.size() - start, limit));
    }
    Truth readChunk(ssize hint)
    {
        TRY(decoder || unsupported("not readable"));
        PyTuple* state = isTelling ? TRY(stateOf(decoder)) : nullptr;
        JSString* method = hasRead1 ? ID(read1) : ID(read);
        JSValue input = TRY(forward(method, pyInt(std::max<ssize>(chunkSize, std::min(std::max(bytesPerCharacter, 1.0) * hint, 0x1p62)))));
        Buffer data;
        if (!data.acquire(input))
            return clearError(), typeError("underlying %U() should have returned a bytes-like object, not '%.200s'", method, input);
        setDecoded(TRY(decode(input, !data.length)));
        bytesPerCharacter = decoded->length() ? static_cast<double>(data.length) / strLength(decoded) : 0;
        if (state) {
            snapshotInput = asBytesObject(TRY(ty().bytes->sq_concat(state->at(0), input)));
            snapshotFlags = state->at(1);
        }
        return data.length || decoded->length();
    }
    bool locate(Cookie&, PyBytes* input);

    ssize chunkSize { 8192 };
    ssize decodedUsed { 0 };
    ssize pendingCount { 0 };
    double bytesPerCharacter { 0 };
    uint8_t knownEncoding { 0 };
    bool isLineBuffered { false };
    bool writesThrough { false };
    bool isSeekable { false };
    bool isTelling { false };
    bool hasRead1 { false };
    bool isAtStart { false };
    bool isFinalizing { false };
};

static bool warnOfDefaultEncoding(int level) { return !rt().config.warnDefaultEncoding || warn(ty().EncodingWarning, STR("'encoding' argument not specified"), level); }
static JSString* defaultEncoding() { return rt().config.utf8Mode ? STR("utf-8") : ID(locale); }

PY_TYPE(TextIOWrapper, "_io.TextIOWrapper", PyTextIO, TextIOBase)
INIT(TextIOWrapper)(PyTextIO* self, JSValue buffer, const CString& encoding, JSValue errors, const CString& newline, bool isLineBuffered, bool writesThrough)
{
    PoolScope poolScope;
    self->isReady = false;
    TRY(encoding || warnOfDefaultEncoding(1));
    if (!isStr(errors = unlessNone(errors) ?: ID(strict)))
        return typeError("TextIOWrapper() argument 'errors' must be str or None, not %.50s", errors);
    TRY(checkEncodingAndErrors(nullptr, TRY(utf8WithoutNulls(errors))) && (self->isValidNewline(newline) || valueError("illegal newline value: %s", newline)));
    PyTextIO::forEachField(self, [](auto& field) { field.clear(), settle(); });
    self->decoder.clear(), settle();
    self->decodedUsed = self->pendingCount = self->bytesPerCharacter = self->isAtStart = false;
    TRY(self->setCodec(encoding ? newStr(encoding) : defaultEncoding(), errors, [&](JSValue name) {
        self->encoding = name;
        self->chunkSize = 8192;
        self->isLineBuffered = isLineBuffered;
        self->writesThrough = writesThrough;
        self->newline = newline ? intern(newline) : nullptr;
        self->buffer = buffer;
    }));
    if (typeOf(self)->spec && typeOf(buffer)->layout.classInfo == PyBuffered::info())
        self->file = as<PyBuffered>(buffer)->file;
    self->isSeekable = self->isTelling = TRY(isTrue(callMethod(buffer, ID(seekable))));
    self->hasRead1 = TRY(hasAttr(buffer, ID(read1)));
    return (self->isReady = self->fixEncoderState()) && (watchBefore(self, buffer), true);
}
DEF(TextIOWrapper, reconfigure)(PyTextIO* self, JSValue encoding, JSValue errors, JSValue newline /* = { } */, JSValue lineBuffering, JSValue writeThrough)
{
    for (auto [name, value] : { std::pair { "encoding", encoding }, { "errors", errors }, { "newline", newline } })
        TRY(!unlessNone(value) || isStr(value) || typeError("reconfigure() argument '%s' must be str or None, not %s", name, value));
    bool changesCodec = !isNone(encoding) || !isNone(errors) || newline;
    if (self->decoded && changesCodec)
        return unsupported("It is not possible to set the encoding or newline of stream after the first read");
    TRY(!unlessNone(newline) || self->isValidNewline(TRY(utf8(newline))) || valueError("illegal newline value: %s", utf8(newline)->data()));
    bool isLineBuffered = isNone(lineBuffering) ? self->isLineBuffered : TRY(toInt64(lineBuffering));
    bool writesThrough = isNone(writeThrough) ? self->writesThrough : TRY(toInt64(writeThrough));
    TRY(flush(self) && self->checkAttached());
    self->bytesPerCharacter = 0;
    if (newline)
        self->setNewline(newline);
    TRY(!changesCodec || (self->setCodec(unlessNone(encoding) ?: noted(self->encoding), unlessNone(errors) ?: isNone(encoding) ? noted(self->errors) : ID(strict)) && self->fixEncoderState()));
    self->isLineBuffered = isLineBuffered;
    self->writesThrough = writesThrough;
    return None;
}
DEF(TextIOWrapper, detach)(PyTextIO* self) { return flush(self) && self->attachedBuffer() ? self->buffer.take() : JSValue(); }
DEF(TextIOWrapper, write)(PyTextIO* self, StrObject given)
{
    TRY(self->checkOpen() && (self->encoder || unsupported("not writable")));
    JSString* text = TRY(self->translateForWriting(asStr(given)));
    bool endsLine = self->isLineBuffered && view(text).contains([](char16_t c) { return c == '\n' || c == '\r'; });
    PyBytes* encoded = self->knownEncoding < 3 && text->is8Bit() && text->length() < self->chunkSize && isASCII(text) ? nullptr : TRY(self->encode(text == asStr(given) ? given.value : text));
    KeptString kept { text };
    Bytes data = encoded ? encoded->span() : bytesOf(asciiView(text));
    if (std::ssize(data) >= self->chunkSize) {
        while (self->pendingCount)
            TRY(self->flushPending());
        self->pending = encoded;
    } else {
        if (PyBytes* old = self->pending.get() ?: emptyBytes(); self->pendingCount + std::ssize(data) >= old->size())
            memcpy((self->pending = TRY(newBytes((self->pendingCount + data.size()) * 2 + 128)))->data(), old->data(), self->pendingCount);
        std::ranges::copy(data, self->pending->data() + self->pendingCount);
        if (!encoded && given.value.isObject() && text == asStr(given) && !data.empty()) [[unlikely]]
            (self->pendingObjects = self->pendingObjects.get() ?: newList())->append(given);
    }
    TRY(((self->pendingCount += data.size()) < self->chunkSize && !endsLine && !self->writesThrough) || self->flushPending());
    TRY(!endsLine || self->forward(ID(flush)));
    if (self->snapshotInput)
        self->forgetPosition();
    return !self->decoder || callMethod(self->decoder, ID(reset)) ? pyInt(strLength(asStr(given))) : JSValue();
}
DEF(TextIOWrapper, read)(PyTextIO* self, SizeOrNone count)
{
    TRY(self->checkOpen() && (self->decoder || unsupported("not readable")) && self->flushPending());
    if (count < 0) {
        JSString* rest = TRY(self->decode(TRY(unlessNone(TRY(self->forward(ID(read)))) ?: raise(ty().BlockingIOError, "Read returned None.")), true));
        JSString* result = concat(self->takeDecoded(-1), rest);
        if (self->snapshotInput)
            self->forgetPosition();
        return result;
    }
    JSString* result = self->takeDecoded(count);
    for (ssize remaining = count - strLength(result); remaining > 0 && TRY(retrying([&] { return self->readChunk(remaining); })); remaining -= self->decodedUsed)
        result = TRY(concat(result, self->takeDecoded(remaining)));
    return result;
}
DEF(TextIOWrapper, readline)(PyTextIO* self, ssize limit)
{
    TRY(self->checkOpen() && self->flushPending());
    JSString* line = emptyStr();
    for (bool followsReturn = false;; self->setDecoded(nullptr)) {
        while (!self->decoded || !self->decoded->length()) {
            if (!TRY(retrying([&] { return self->readChunk(0); })))
                return self->forgetPosition(), line;
        }
        ssize start = self->decodedUsed;
        ssize length = followsReturn && view(self->decoded)[0] == '\n' ? 1 : Str(self->decoded.get()).visit([&](auto text) { return self->lineLength(text.subspan(start)); });
        line = TRY(concat(line, self->takeDecoded(std::min<size_t>(length ?: -1, limit))));
        if (length || !(limit -= self->decodedUsed - start))
            return line;
        followsReturn = self->decodedUsed > start && view(self->decoded).endsWith('\r');
    }
}
DEF(TextIOWrapper, seek)(PyTextIO* self, JSValue position, int whence = 0)
{
    TRY(self->checkSeekable() && (isValidIndex(whence, 3) || valueError("invalid whence (%d, should be 0, 1 or 2)", whence)));
    if (whence && !TRY(equals(position, pyInt(0))))
        return unsupported(whence == SEEK_CUR ? "can't do nonzero cur-relative seeks" : "can't do nonzero end-relative seeks");
    if (whence == SEEK_END) {
        TRY(flush(self));
        self->forgetPosition();
        TRY_KEEPING((!self->decoder || SUCCEEDS(callMethod(self->decoder, ID(reset)))) && (position = callAttr(self->attachedBuffer(), ID(seek), pyInt(0), pyInt(2))));
        return self->resetEncoder(TRY(equals(position, pyInt(0)))) ? position : JSValue();
    }
    if (TRY_KEEPING(compare(position = whence ? TRY(callMethod(self, ID(tell))) : position, pyInt(0), LT)))
        return valueError("negative seek position %R", position);
    Cookie cookie;
    TRY(flush(self) && intToByteArray(TRY(toInt(position)), cookie.bytes(), true, false) && self->forward(ID(seek), pyInt(cookie.start)));
    self->forgetPosition();
    TRY(self->decoder ? self->restoreDecoder(cookie) : !cookie.charactersToSkip || unsupported("not readable"));
    self->snapshotInput = !cookie.charactersToSkip ? emptyBytes() : TRY(expectBytes(self->forward(ID(read), pyInt(cookie.bytesToFeed)), ty().TypeError, "underlying read() should have returned a bytes object, not '%.200s'"));
    self->snapshotFlags = pyInt(cookie.decoderFlags);
    if (cookie.charactersToSkip) {
        self->setDecoded(TRY(self->decode(self->snapshotInput, cookie.bytes().back())));
        TRY(isValidIndex(cookie.charactersToSkip, strLength(self->decoded) + 1) || raise(ty().OSError, "can't restore logical file position"));
        self->decodedUsed = cookie.charactersToSkip;
    }
    return self->resetEncoder(cookie.isStartOfStream()) ? position : JSValue();
}

// Finds the nearest point from which decoding can start over.
bool PyTextIO::locate(Cookie& cookie, PyBytes* input)
{
    int& toSkip = cookie.charactersToSkip;
    int flags;
    auto feed = [&](ssize start, ssize count) -> Size { return strLength(TRY(expectDecoded(callAttr(decoder, ID(decode), newBytes(input->span().subspan(start, count)))))); };
    auto bufferedCount = [&] -> Size {
        PyTuple* state = TRY(stateOf(decoder));
        flags = TRY(hasIndex(state->at(1)) ? toCInt(state->at(1)) : typeError("illegal decoder state"));
        return asBytesObject(state->at(0))->size();
    };
    ssize skipped = std::min<ssize>(bytesPerCharacter * toSkip, input->size());
    for (ssize back = 1; TRY(restoreDecoder(cookie)) && skipped > 0;) {
        ssize count = TRY(feed(0, skipped));
        ssize excess = count > toSkip ? back : TRY(bufferedCount());
        if (!excess) {
            cookie.decoderFlags = flags;
            toSkip -= count;
            break;
        }
        skipped = std::max<ssize>(skipped - excess, 0);
        back = count > toSkip ? back * 2 : 1;
    }
    cookie.start += skipped;
    for (ssize count = 0; count < toSkip; ++skipped) {
        if ((cookie.needsEOF = skipped == input->size()))
            return count + strLength(TRY(expectDecoded(callAttr(decoder, ID(decode), emptyBytes(), True)))) >= toSkip || raise(ty().OSError, "can't reconstruct logical file position");
        count += TRY(feed(skipped, 1));
        ++cookie.bytesToFeed;
        if (!TRY(bufferedCount()) && count <= toSkip) {
            cookie.start += std::exchange(cookie.bytesToFeed, 0);
            toSkip -= std::exchange(count, 0);
            cookie.decoderFlags = flags;
        }
    }
    return true;
}
DEF(TextIOWrapper, tell)(PyTextIO* self)
{
    TRY(self->checkSeekable() && (self->isTelling || raise(ty().OSError, "telling position disabled by next() call")) && self->flushPending() && flush(self));
    JSValue position = TRY(self->forward(ID(tell)));
    PyBytes* input = TRY_OR(return position, self->decoder ? self->snapshotInput.get() : nullptr);
    Cookie cookie { TRY(toInt64(position)) - input->size(), TRY(toCInt(self->snapshotFlags)), 0, static_cast<int>(self->decodedUsed) };
    if (cookie.charactersToSkip) {
        JSValue state = TRY(callMethod(self->decoder, ID(getstate)));
        self->locate(cookie, input);
        PyException* error = takeError();
        TRY(!!orChain(error, callMethod(self->decoder, ID(setstate), state)));
    }
    return intFromByteArray(cookie.bytes(), true, false);
}
DEF(TextIOWrapper, truncate)(PyTextIO* self, JSValue position) { return self->checkAttached() && flush(self) ? self->forward(ID(truncate), position) : JSValue(); }
SLOT(TextIOWrapper, tp_repr)(PyTextIO* self)
{
    return !self->isReady ? uninitialized() : unlessReentered(self, [&] -> JSValue {
        JSValue name = TRY(nameOfStream(self));
        JSString* start = TRY(format(name ? "<%.100s name=%R" : "<%.100s", self, name));
        JSValue mode = TRY(getOptionalAttr(self, ID(mode)));
        return mode ? format("%U mode=%R encoding=%R>", start, mode, self->encoding) : format("%U encoding=%R>", start, self->encoding);
    });
}
DEF(TextIOWrapper, fileno)(PyTextIO* self) { return self->forward(ID(fileno)); }
DEF(TextIOWrapper, seekable)(PyTextIO* self) { return self->forward(ID(seekable)); }
DEF(TextIOWrapper, readable)(PyTextIO* self) { return self->forward(ID(readable)); }
DEF(TextIOWrapper, writable)(PyTextIO* self) { return self->forward(ID(writable)); }
DEF(TextIOWrapper, isatty)(PyTextIO* self) { return self->forward(ID(isatty)); }
DEF(TextIOWrapper, flush)(PyTextIO* self)
{
    TRY(self->checkOpen());
    self->isTelling = self->isSeekable;
    return self->flushPending() ? self->forward(ID(flush)) : JSValue();
}
DEF(TextIOWrapper, close)(PyTextIO* self)
{
    if (TRY(self->checkAttached() ? TIDY(isTrue(getAttr(self->buffer, ID(closed)))) : std::nullopt) || !self->buffer)
        return None;
    if (self->isFinalizing && !SUCCEEDS(self->forward(ID(_dealloc_warn), self)))
        clearError();
    flush(self);
    PyException* error = takeError();
    return orChain(error, self->forward(ID(close)));
}
SLOT(TextIOWrapper, tp_iternext)(PyTextIO* self)
{
    TRY(self->checkAttached());
    self->isTelling = false;
    if (JSValue line = self->nextLine([&] { return TextIOWrapper_readline(self, -1); }); line || hasError())
        return line;
    self->snapshotInput.clear();
    self->isTelling = self->isSeekable;
    return { };
}
ALIAS(TextIOWrapper, __getstate__, FileIO, __getstate__)
MEMBER(TextIOWrapper, encoding, encoding)
MEMBER(TextIOWrapper, line_buffering, isLineBuffered)
MEMBER(TextIOWrapper, write_through, writesThrough)
MEMBER(TextIOWrapper, _finalizing, isFinalizing, Writable)
GETTER(TextIOWrapper, name)(PyTextIO* self) { return getAttr(self->attachedBuffer(), ID(name)); }
GETTER(TextIOWrapper, closed)(PyTextIO* self) { return self->isReady ? getAttr(self->attachedBuffer(), ID(closed)) : True; }
GETTER(TextIOWrapper, newlines)(PyTextIO* self) { return self->checkAttached() ? orNone(TRY(getOptionalAttr(orNone(self->decoder), ID(newlines)))) : JSValue(); }
GETTER(TextIOWrapper, errors)(PyTextIO* self) { return self->isReady ? self->errors.get() : uninitialized(); }
GETTER(TextIOWrapper, buffer)(PyTextIO* self) { return self->attachedBuffer(); }
GETTER(TextIOWrapper, _CHUNK_SIZE)(PyTextIO* self) { return self->checkAttached() ? pyInt(self->chunkSize) : JSValue(); }
SETTER(TextIOWrapper, _CHUNK_SIZE)(PyTextIO* self, Given value)
{
    TRY(self->checkAttached());
    ssize size = TRY(toSize(value, ty().ValueError));
    return size > 0 ? !!(self->chunkSize = size) : valueError("a strictly positive integer is required");
}

PY_MODULE(io, "_io")(PyModule* module)
{
    ADD_CONSTANTS(module, DEFAULT_BUFFER_SIZE);
    for (PyType* type : { asType(unsupportedOperation()), ty().BlockingIOError, TYPE(NewlineDecoder), TYPE(BytesIOBuffer), TYPE(IOBase), TYPE(TextIOBase), TYPE(BufferedIOBase), TYPE(RawIOBase), TYPE(BytesIO),
        TYPE(BufferedWriter), TYPE(BufferedReader), TYPE(BufferedRWPair), TYPE(BufferedRandom), TYPE(FileIO), TYPE(StringIO), TYPE(TextIOWrapper) })
        module->add(type);
    return true;
}
DEF(io, open)(JSValue file, const CString& mode, int buffering, const CString& encoding, const CString& errors, const CString& newline, bool closesFile, JSValue opener)
{
    JSValue path = isNumber(file) ? file : TRY(fsPath(file));
    if (!std::ranges::all_of(mode.view(), [&](char c) { return strchr("xrwa+tb", c) && std::ranges::count(mode.view(), c) == 1; }))
        return valueError("invalid mode: '%s'", mode);
    auto has = [&](char c) { return mode.view().contains(c); };
    std::string rawMode("xrwa+");
    std::erase_if(rawMode, std::not_fn(has));
    if (has('t') && has('b'))
        return valueError("can't have text and binary mode at once");
    if (rawMode.size() - has('+') > 1)
        return valueError("must have exactly one of create/read/write/append mode");
    if (has('b') && (encoding || errors || newline))
        return valueError("binary mode doesn't take %s argument", encoding ? "an encoding" : errors ? "an errors" : "a newline");
    TRY(!has('b') || buffering != 1 || warn(ty().RuntimeWarning, STR("line buffering (buffering=1) isn't supported in binary mode, the default buffer size will be used")));
    auto* raw = make<PyFileIO>(TYPE(FileIO));
    TRY(FileIO___init__(raw, path, WTF::move(rawMode), closesFile, opener));
    JSValue outermost = raw;
    auto wrap = [&] -> JSValue {
        if (!buffering)
            return has('b') ? raw : valueError("can't have unbuffered text I/O");
        auto* buffer = make<PyBuffered>(has('+') ? TYPE(BufferedRandom) : has('r') ? TYPE(BufferedReader) : TYPE(BufferedWriter));
        TRY(buffer->initialize(raw, buffering > 1 ? buffering : std::clamp<ssize>(smallIntValue(FileIO_get__blksize(raw)), DEFAULT_BUFFER_SIZE, 8 * MB), raw->isReadable, raw->isWritable));
        if (outermost = buffer; has('b'))
            return buffer;
        auto* text = make<PyTextIO>(TYPE(TextIOWrapper));
        return TextIOWrapper___init__(text, buffer, encoding, newStrOrNone(errors), newline, buffering == 1 || (buffering < 0 && FileIO__isatty_open_only(raw).isTrue()), false) && setAttr(text, ID(mode), newStr(mode)) ? text : nullptr;
    };
    if (JSValue result = wrap())
        return result;
    PyException* error = takeError();
    return orChain(error, callMethod(outermost, ID(close)));
}
DEF(io, text_encoding)(JSValue encoding, int level) { return unlessNone(encoding) ?: warnOfDefaultEncoding(level) ? defaultEncoding() : nullptr; }
void didUseSource(JSValue path)
{
    if (PyBytes* name = rt().ownsVM ? nullptr : fsEncode(path))
        rt().loadsAgain |= embedder.watchFile(name->chars(), name->size());
    clearError();
}
// A file may change twice in a second. Given a wrong hash, importlib goes by hashes from then on.
static bool goesByTime(const char* cache)
{
    auto caller = frameInfoAt(1);
    TRY(caller && equalStrings(asStr(caller->code->qualname), "SourceLoader.get_code") && std::string_view(cache).ends_with(".pyc") && !strstr(cache, "/lib/python3") && !strstr(cache, "/site-packages/") && rt().config.checkHashBasedPycs != "never");
    char header[5] { };
    int file = open(cache, O_RDONLY | O_CLOEXEC);
    bool goesByHash = file >= 0 && read(file, header, sizeof(header)) == sizeof(header) && !memcmp(header, &pycMagicNumberToken, 4) && (header[4] & 1);
    return file >= 0 && close(file), !goesByHash;
}
DEF(io, open_code)(StrObject path)
{
    didUseSource(path);
    if (JSValue file = TRY(openCodeWithHook(path)))
        return file;
    if (PyBytes* name = fsEncode(path); !name)
        clearError();
    else if (isEmbedded(name->chars()) && EmbeddedFile(name->chars()).size >= 0)
        return AUDIT("open", path, STR("r"), pyInt(O_CLOEXEC)) ? call(TYPE(BytesIO), TRY(EmbeddedFile(name->chars()).read())) : JSValue();
    else if (int header[4] { pycMagicNumberToken, 3 }; rt().loadsAgain && goesByTime(name->chars()))
        return call(TYPE(BytesIO), newBytes(asByteSpan(header)));
    return callMethod(importModule(ID(_io)), ID(open), path.value, STR("rb"));
}

bool isOnlyFinalizedInCycles(JSCell* cell) { return typeOf(cell)->spec && (cell->inherits<PyBytesIO>() || cell->inherits<PyStringIO>() || cell->inherits<PyBufferedPair>()); }
uint64_t* birthOfStream(JSCell* cell)
{
    const ClassInfo* info = TRY(cell->type() == PyObjectType ? cell->classInfo() : nullptr);
    return info == PyBytesIO::info() ? &static_cast<PyBytesIO*>(cell)->birth : info == PyStringIO::info() ? &static_cast<PyStringIO*>(cell)->birth : nullptr;
}
bool closesUnnoticed(JSCell* cell)
{
    auto* buffered = static_cast<PyBuffered*>(cell);
    return (cell->inherits<PyTextIO>() ? as<PyTextIO>(cell)->file && !as<PyTextIO>(cell)->pendingCount : cell->inherits<PyFileIO>() ? !as<PyFileIO>(cell)->closesFile
        : cell->inherits<PyBuffered>() && buffered->file && buffered->writeEnd <= buffered->writePosition && buffered->isReadable != buffered->isWritable && !buffered->lock.count) && typeOf(cell)->spec && !mayHideMethods(asObject(cell));
}
JSValue underlyingStream(JSValue stream) { return stream.inherits<PyTextIO>() ? as<PyTextIO>(stream)->buffer : stream.inherits<PyBuffered>() ? as<PyBuffered>(stream)->raw : JSValue(); }

#include "PyIO.inc"

} // namespace JSC::Py
