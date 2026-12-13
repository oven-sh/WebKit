#define __APPLE_USE_RFC_3542
#include "config.h"
#include "PyCAPI.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#if OS(LINUX)
#include <linux/can.h>
#include <linux/can/bcm.h>
#include <linux/can/isotp.h>
#include <linux/can/j1939.h>
#include <linux/can/raw.h>
#include <linux/if_alg.h>
#include <linux/netlink.h>
#include <linux/qrtr.h>
#include <linux/tipc.h>
#include <linux/vm_sockets.h>
#include <netpacket/packet.h>
#include <sys/epoll.h>
#else
#include <sys/event.h>
#undef AF_VSOCK
#endif
#if OS(DARWIN)
#include <sys/kern_control.h>
#include <sys/sys_domain.h>
#endif

namespace JSC::Py {

#if !OS(LINUX)
constexpr int AF_VSOCK = -1, AF_ALG = -1;
#endif
#if OS(DARWIN)
constexpr int SOCK_CLOEXEC = 0;
static int accept4(int fd, sockaddr* address, socklen_t* size, int) { return accept(fd, address, size); }
#endif
static JSValue noneOrError(int result) { return result < 0 ? osError() : None; }
static int inMilliseconds(const Deadline& deadline) { return deadline.time < 0 ? -1 : clampTo<int>(divideTime(deadline.remaining(), 1'000'000, Round::Ceiling)); }

// select

static std::optional<Nanoseconds> toTimeout(JSValue value, std::optional<Nanoseconds> (*convert)(JSValue, Round))
{
    return isNone(value) ? -1 : TRY_OR(return swallow(ty().TypeError) ? typeError("timeout must be a real number or None, not %T", value) : Failure(), convert(value, Round::Up));
}
PY_MACROS(addSelectConstants, PIPE_BUF, POLLIN, POLLPRI, POLLOUT, POLLERR, POLLHUP, POLLNVAL, POLLRDNORM, POLLRDBAND, POLLWRNORM, POLLWRBAND, POLLMSG, POLLRDHUP, EPOLLIN, EPOLLOUT, EPOLLPRI, EPOLLERR, EPOLLHUP,
    EPOLLRDHUP, EPOLLET, EPOLLONESHOT, EPOLLEXCLUSIVE, EPOLLRDNORM, EPOLLRDBAND, EPOLLWRNORM, EPOLLWRBAND, EPOLLMSG, EPOLLWAKEUP, EPOLL_CLOEXEC, EVFILT_READ, EVFILT_WRITE, EVFILT_AIO, EVFILT_VNODE, EVFILT_PROC, EVFILT_SIGNAL,
    EVFILT_TIMER, EV_ADD, EV_DELETE, EV_ENABLE, EV_DISABLE, EV_ONESHOT, EV_CLEAR, EV_SYSFLAGS, EV_FLAG1, EV_EOF, EV_ERROR, NOTE_LOWAT, NOTE_DELETE, NOTE_WRITE, NOTE_EXTEND, NOTE_ATTRIB, NOTE_LINK, NOTE_RENAME, NOTE_REVOKE,
    NOTE_EXIT, NOTE_FORK, NOTE_EXEC, NOTE_PCTRLMASK, NOTE_PDATAMASK, NOTE_TRACK, NOTE_CHILD, NOTE_TRACKERR)
DEF(select, select)(JSValue forReading, JSValue forWriting, JSValue forErrors, JSValue timeoutValue)
{
    Nanoseconds timeout = TRY(toTimeout(timeoutValue, timeFromSeconds));
    TRY(timeout >= 0 || isNone(timeoutValue) || valueError("timeout must be non-negative"));
    std::array<fd_set, 3> sets { };
    Vector<std::pair<int, int>> files;
    PyList* objects = newList();
    for (int kind = 0; JSValue given : { forReading, forWriting, forErrors }) {
        FastSequence sequence = TRY(FastSequence::of(given, "arguments 1-3 must be sequences"));
        for (ssize i = 0; i < sequence.size() && objects->append(sequence[i]); ++i) {
            files.append({ kind, TRY(toFileDescriptor(sequence[i])) });
            TRY(files.last().second >= FD_SETSIZE ? valueError("filedescriptor out of range in select()") : i < FD_SETSIZE || valueError("too many file descriptors in select()"));
            FD_SET(files.last().second, &sets[kind]);
        }
        ++kind;
    }
    timeout = TRY(yieldToEventLoop(WTF::map(files, [](auto file) { return pollfd { file.second, std::array<short, 3> { POLLIN, POLLOUT, POLLPRI }[file.first] }; }).span(), timeout));
    TRY(!!noneOrError(TRY(retryingCall([&, deadline = Deadline(timeout)] {
        int64_t microseconds = divideTime(deadline.remaining(), 1000, Round::Ceiling);
        timeval interval { microseconds / 1'000'000, static_cast<int>(microseconds % 1'000'000) };
        return select(FD_SETSIZE, &sets[0], &sets[1], &sets[2], timeout < 0 ? nullptr : &interval);
    }))));
    PyTuple* result = tupleOf(newList(), newList(), newList());
    for (ssize i = 0; auto [kind, file] : files) {
        if (JSValue object = objects->at(i++); FD_ISSET(file, &sets[kind]))
            asList(result->at(kind))->append(object);
    }
    return result;
}

struct PyPoll : PyObject {
    PY_CELL(PyPoll, PyObject)
    PY_FIELDS(PyDict*, events)
    bool isPolling { false };
};
PY_TYPE(poll, "select.poll", PyPoll, object)
DEF(select, poll)()
{
    auto* self = make<PyPoll>(TYPE(poll));
    self->events = newDict();
    return self;
}
DEF(poll, register)(PyPoll* self, FileDescriptor fd, unsigned short events = POLLIN | POLLPRI | POLLOUT) { return noneIf(self->events->set(pyInt(+fd), pyInt(events))); }
DEF(poll, modify)(PyPoll* self, FileDescriptor fd, unsigned short events) { return *self->events->contains(pyInt(+fd)) ? poll_register(self, fd, events) : noneOrError(-(errno = ENOENT)); }
DEF(poll, unregister)(PyPoll* self, FileDescriptor fd) { return noneIf(self->events->remove(pyInt(+fd))); }
DEF(poll, poll)(PyPoll* self, JSValue timeout)
{
    Deadline deadline = TRY(toTimeout(timeout, timeFromMilliseconds));
    TRY(!self->isPolling || runtimeError("concurrent poll() invocation"));
    SetForScope polling(self->isPolling, true);
    Vector<pollfd, 8> files;
    for (auto [file, events] : *self->events)
        files.append({ file.asInt32(), static_cast<short>(events.asInt32()) });
    deadline = TRY(yieldToEventLoop(files.span(), deadline.remaining()));
    TRY(!!noneOrError(TRY(retryingCall([&] { return poll(files.mutableSpan().data(), files.size(), inMilliseconds(deadline)); }))));
    PyList* result = newList();
    for (auto& file : files)
        TRY(!file.revents || result->append(tupleOf(pyInt(file.fd), pyInt(file.revents & 0xffff))));
    return result;
}

#if OS(LINUX)
struct PyEpoll : PyObject {
    PY_CELL(PyEpoll, PyObject)
    void willDie() { close(fd); }
    bool isOpen() { return fd >= 0 || valueError("I/O operation on closed epoll object"); }
    JSValue control(int operation, int file, unsigned events)
    {
        epoll_event event { events, { .fd = file } };
        return isOpen() ? noneOrError(epoll_ctl(fd, operation, file, &event)) : JSValue();
    }
    int fd;
};
PY_TYPE(epoll, "select.epoll", PyEpoll, object)
CLASSMETHOD(epoll, fromfd)(PyType* type, int fd)
{
    auto* self = make<PyEpoll>(type);
    return (self->fd = fd == -1 ? epoll_create1(EPOLL_CLOEXEC) : fd) >= 0 ? self : osError();
}
NEW(epoll, "(sizehint=-1, flags=0)")(PyType* type, int size, int flags) { return size <= 0 && size != -1 ? valueError("negative sizehint") : flags & ~EPOLL_CLOEXEC ? raise(ty().OSError, "invalid flags") : epoll_fromfd(type, -1); }
DEF(epoll, close)(PyEpoll* self) { return noneOrError(self->fd < 0 ? 0 : close(std::exchange(self->fd, -1))); }
DEF(epoll, fileno)(PyEpoll* self) { return self->isOpen() ? pyInt(self->fd) : JSValue(); }
DEF(epoll, register)(PyEpoll* self, FileDescriptor fd, Masked<unsigned> events = EPOLLIN | EPOLLPRI | EPOLLOUT) { return self->control(EPOLL_CTL_ADD, fd, events); }
DEF(epoll, modify)(PyEpoll* self, FileDescriptor fd, Masked<unsigned> events) { return self->control(EPOLL_CTL_MOD, fd, events); }
DEF(epoll, unregister)(PyEpoll* self, FileDescriptor fd) { return self->control(EPOLL_CTL_DEL, fd, 0); }
DEF(epoll, poll)(PyEpoll* self, JSValue timeoutValue, int limit)
{
    Nanoseconds timeout = TRY(self->isOpen() ? toTimeout(timeoutValue, timeFromSeconds) : std::nullopt);
    TRY(std::in_range<int>(timeout / 1'000'000) ? limit == -1 || limit > 0 || valueError("maxevents must be greater than 0, got %d", limit) : overflowError("timeout is too large"));
    Vector<epoll_event, 16> events(limit < 0 ? FD_SETSIZE - 1 : limit);
    Deadline deadline = TRY(yieldToEventLoop({ { { self->fd, POLLIN } } }, timeout));
    int count = TRY(retryingCall([&] { return epoll_wait(self->fd, events.mutableSpan().data(), events.size(), inMilliseconds(deadline)); }));
    PyList* result = TRY(count < 0 ? osError() : newList(count));
    while (count--)
        result->set(count, tupleOf(pyInt(+events[count].data.fd), pyInt(+events[count].events)));
    return result;
}
DEF(epoll, __enter__)(PyEpoll* self) { return self->isOpen() ? self : nullptr; }
DEF(epoll, __exit__)(JSValue self, JSValue, JSValue, JSValue) { return callMethod(self, ID(close)); }
GETTER(epoll, closed)(PyEpoll* self) { return pyBool(self->fd < 0); }
#else
struct PyKevent : PyObject {
    PY_CELL(PyKevent, PyObject)
    auto fields() { return std::tie(ident, filter, flags, filterFlags, data, userData); }
    uint64_t ident { 0 }, userData { 0 };
    int64_t data { 0 };
    int filter { 0 };
    unsigned flags { 0 }, filterFlags { 0 };
};
PY_TYPE(kevent, "select.kevent", PyKevent, object)
MEMBER(kevent, ident, ident, 0)
MEMBER(kevent, filter, filter, 0)
MEMBER(kevent, flags, flags, 0)
MEMBER(kevent, fflags, filterFlags, 0)
MEMBER(kevent, data, data, 0)
MEMBER(kevent, udata, userData, 0)
INIT(kevent, "ParseKeywords:kevent(ident, filter=EVFILT_READ, flags=EV_ADD, fflags=0, data=0, udata=0)")(PyKevent* self, JSValue ident, short filter, Masked<uint16_t> flags, Masked<unsigned> filterFlags, int64_t data, Masked<uint64_t> userData)
{
    return self->fields() = std::tuple { hasIndex(ident) ? TRY(toUnsignedArgument(ident, "kqueue event identifier")) : TRY(toFileDescriptor(ident)), filter, +flags, +filterFlags, data, +userData }, true;
}
SLOT(kevent, tp_repr)(PyKevent* self) { return format("<select.kevent ident=%zu filter=%d flags=0x%x fflags=0x%x data=0x%llx udata=0x%llx>", self->ident, self->filter, self->flags, self->filterFlags, self->data, self->userData); }
SLOT(kevent, tp_richcompare)(PyKevent* self, JSValue other, CompareOp op) { return isInstanceOf(other, TYPE(kevent)) ? pyBool(compareWith(op, self->fields(), as<PyKevent>(other)->fields())) : NotImplemented; }

struct PyKqueue : PyObject {
    PY_CELL(PyKqueue, PyObject)
    int& fd() { return file = process == getpid() ? file : -1; } // Children do not inherit it.
    bool isOpen() { return fd() >= 0 || valueError("I/O operation on closed kqueue object"); }
    int file;
    pid_t process { getpid() };
};
PY_TYPE(kqueue, "select.kqueue", PyKqueue, object)
CLASSMETHOD(kqueue, fromfd)(PyType* type, int fd)
{
    auto* self = make<PyKqueue>(type);
    return (self->file = fd == -1 ? kqueue() : fd) < 0 ? osError() : fd != -1 || setInheritable(self->file, false) ? self : nullptr;
}
NEW(kqueue)(PyType* type) { return kqueue_fromfd(type, -1); }
SLOT(kqueue, tp_finalize)(PyKqueue* self) { close(std::exchange(self->fd(), -1)); }
DEF(kqueue, close)(PyKqueue* self) { return noneOrError(self->fd() < 0 ? 0 : close(std::exchange(self->file, -1))); }
DEF(kqueue, fileno)(PyKqueue* self) { return self->isOpen() ? pyInt(self->file) : JSValue(); }
DEF(kqueue, control)(PyKqueue* self, JSValue list, int limit, JSValue timeoutValue)
{
    Nanoseconds timeout = TRY(!self->isOpen() ? std::nullopt : limit < 0 ? valueError("Length of eventlist must be 0 or positive, got %d", limit) : toTimeout(timeoutValue, timeFromSeconds));
    TRY(timeout >= 0 || isNone(timeoutValue) || valueError("timeout must be positive or None"));
    Vector<struct kevent, 16> changes, events(limit);
    for (JSValue item : *TRY(toTuple(unlessNone(list) ?: emptyTuple(), "changelist is not iterable"))) {
        auto* change = TRY(isInstanceOf(item, TYPE(kevent)) ? as<PyKevent>(item) : typeError("changelist must be an iterable of select.kevent objects"));
        changes.append({ });
        EV_SET(&changes.last(), change->ident, change->filter, change->flags, change->filterFlags, change->data, std::bit_cast<void*>(change->userData));
    }
    Deadline deadline = isNone(list) ? TRY(yieldToEventLoop({ { { self->file, POLLIN } } }, timeout)) : timeout;
    int count = TRY(retryingCall([&] {
        Nanoseconds remaining = deadline.remaining();
        timespec time { remaining / 1'000'000'000, remaining % 1'000'000'000 };
        return kevent(self->file, changes.begin(), changes.size(), events.begin(), limit, remaining < 0 ? nullptr : &time);
    }));
    PyList* result = TRY(count < 0 ? osError() : newList());
    for (auto& event : events.span().first(count)) {
        auto* item = make<PyKevent>(TYPE(kevent));
        item->fields() = std::tuple { +event.ident, +event.filter, +event.flags, +event.fflags, +event.data, std::bit_cast<uint64_t>(+event.udata) };
        result->append(item);
    }
    return result;
}
GETTER(kqueue, closed)(PyKqueue* self) { return pyBool(self->fd() < 0); }
#endif

PY_MODULE(select, "select")(PyModule* module)
{
#if OS(LINUX)
    module->add(TYPE(epoll));
#else
    module->add(TYPE(kevent)), module->add(TYPE(kqueue));
#endif
    return module->add("error", ty().OSError) && addSelectConstants(module->dict);
}

// Addresses

static JSValue hostErrorType() { return STATE(newExceptionType("socket.herror", ty().OSError)); }
static JSValue resolverErrorType() { return STATE(newExceptionType("socket.gaierror", ty().OSError)); }
static bool checkResolver(int error) { return !error || (error == EAI_SYSTEM ? osError() : raiseObject(resolverErrorType(), tupleOf(pyInt(error), decodeLocale(gai_strerror(error))))); }
using AddressList = std::unique_ptr<addrinfo, decltype([](addrinfo* list) { freeaddrinfo(list); })>;
static AddressList resolve(const char* host, const char* port, const addrinfo& hints)
{
    addrinfo* result;
    return AddressList(checkResolver(allowingThreads([&] { return getaddrinfo(host, port, &hints, &result); })) ? result : nullptr);
}
static JSValue presentation(int family, const void* address)
{
    char buffer[INET6_ADDRSTRLEN];
    return newStr(inet_ntop(family, address, buffer, sizeof(buffer)));
}
struct HostName : EncodedPath { };
static bool convert(JSValue value, HostName& result, Parameter parameter)
{
    bool isArgument = parameter.signature.name;
    if (!isStr(value) && !isBytes(value) && !isByteArray(value))
        return isArgument ? parameter.wrongType("str, bytes or bytearray", value) : typeError("str, bytes or bytearray expected, not %s", value);
    if (!(result.bytes = !isStr(value) ? bytesFromObject(value) : encode(value, !isArgument && isASCII(asStr(value)) ? "ascii" : "idna", nullptr)))
        return !isArgument && typeError("encoding of hostname failed");
    return !textOf(result.bytes->span()).contains('\0') || (isArgument ? parameter.wrongType("encoded string without null bytes", value) : typeError("host name must not contain null character"));
}
static bool parseAddress(const char* caller, const char* family, const char* shape, JSValue value, ssize required, auto&... results)
{
    if (!isTuple(value))
        return typeError("%s(): %s address must be tuple, not %.500s", caller, family, value);
    return isValidIndex(asTuple(value)->size() - required, sizeof...(results) - required + 1) ? parseTuple(nullptr, asTuple(value)->span(), required, results...) : typeError("%s address must be a %s", family, shape);
}

static bool hasAddresses(int family)
{
    constexpr int known[] = { AF_UNIX, AF_INET, AF_INET6,
#if OS(LINUX)
        AF_RDS, AF_NETLINK, AF_QIPCRTR, AF_VSOCK, AF_TIPC, AF_PACKET, AF_CAN, AF_ALG,
#elif OS(DARWIN)
        PF_SYSTEM,
#else
        AF_DIVERT,
#endif
    };
    return std::ranges::contains(known, family) || raise(ty().OSError, "getsockaddrlen: bad family");
}
struct Address {
    bool setHost(std::string_view host, int family)
    {
        if (host == "255.255.255.255" || host == "<broadcast>")
            host = TRY(family == AF_INET6 ? raise(ty().OSError, "address family mismatched") : "255.255.255.255");
        if ((any.sa_family = family != AF_INET6 && inet_pton(AF_INET, host.data(), &v4.sin_addr) > 0 ? AF_INET : family != AF_INET && inet_pton(AF_INET6, host.data(), &v6.sin6_addr) > 0 ? AF_INET6 : AF_UNSPEC))
            return true;
        AddressList list = TRY(host.empty() ? resolve(nullptr, "0", { .ai_flags = AI_PASSIVE, .ai_family = family, .ai_socktype = SOCK_DGRAM }) : resolve(host.data(), nullptr, { .ai_family = family }));
        return host.empty() && list->ai_next ? raise(ty().OSError, "wildcard resolved to multiple address") : !!memcpy(&any, list->ai_addr, list->ai_addrlen);
    }
    bool set([[maybe_unused]] int fd, int family, [[maybe_unused]] int protocol, JSValue value, const char* caller)
    {
        [[maybe_unused]] Masked<unsigned> a, b, c, d, e;
        switch (any.sa_family = family) {
        case AF_UNIX: {
            Buffer path;
            TRY(path.acquire(isStr(value) ? TRY(fsEncode(value)) : value));
            size = __builtin_offsetof(sockaddr_un, sun_path) + std::min<ssize>(path.length, 1000) + (path.length && *path.data);
            return size <= sizeof(local) ? !!memcpy(local.sun_path, path.data, path.length) : raise(ty().OSError, "AF_UNIX path too long");
        }
#if OS(LINUX)
        case AF_RDS:
#elif OS(FREEBSD)
        case AF_DIVERT:
#endif
#if !OS(DARWIN)
            family = AF_INET;
            [[fallthrough]];
#endif
        case AF_INET: case AF_INET6: {
            HostName host;
            int port = -1;
            bool isParsed = family == AF_INET ? parseAddress(caller, "AF_INET", "pair (host, port)", value, 2, host, port) : parseAddress(caller, "AF_INET6", "tuple (host, port[, flowinfo[, scopeid]])", value, 2, host, port, a, b);
            TRY((isParsed ? setHost(+host, family) : swallow(ty().OverflowError)) && (isValidIndex(port, 0x10000) || overflowError("%s(): port must be 0-65535.", caller)));
            v4.sin_port = htons(port);
            if (family == AF_INET)
                return size = sizeof(v4);
            v6.sin6_flowinfo = htonl(a);
            v6.sin6_scope_id = b;
            return a > 0xfffff ? overflowError("%s(): flowinfo must be 0-1048575.", caller) : !!(size = sizeof(v6));
        }
#if OS(LINUX)
        case AF_NETLINK: return parseAddress(caller, "AF_NETLINK", "pair (pid, groups)", value, 2, a, b) && assign(sockaddr_nl { AF_NETLINK, 0, a, b });
        case AF_QIPCRTR: return parseAddress(caller, "AF_QIPCRTR", "pair (node, port)", value, 2, a, b) && assign(sockaddr_qrtr { AF_QIPCRTR, a, b });
        case AF_VSOCK: return parseAddress(caller, "AF_VSOCK", "pair (cid, port)", value, 2, a, b) && assign(sockaddr_vm { AF_VSOCK, 0, b, a });
        case AF_TIPC:
            TRY(parseAddress(caller, "AF_TIPC", "tuple (addr_type, v1, v2, v3[, scope])", value, 4, a, b, c, d, e = TIPC_CLUSTER_SCOPE) && (isValidIndex(a - 1, TIPC_ADDR_ID) || typeError("Invalid address type")));
            return assign(sockaddr_tipc { AF_TIPC, static_cast<uint8_t>(a), static_cast<int8_t>(e), { .nameseq = { a == TIPC_ADDR_ID ? c : b, a == TIPC_ADDR_ID ? b : c, a == TIPC_ADDR_NAMESEQ ? +d : 0 } } });
        case AF_PACKET: {
            CString interface;
            int number, packetType = PACKET_HOST, hardwareType = 0;
            Buffer hardware;
            if (!parseAddress(caller, "AF_PACKET", "tuple of two to five elements", value, 2, interface, number, packetType, hardwareType, hardware))
                return swallow(ty().OverflowError) && overflowError("%s(): address argument out of range", caller);
            int index = TRY_OR(return osError(), if_nametoindex(interface));
            TRY(hardware.length > 8 ? valueError("Hardware address must be 8 bytes or less") : isValidIndex(number, 0x10000) || overflowError("%s(): proto must be 0-65535.", caller));
            assign(sockaddr_ll { AF_PACKET, htons(number), index, static_cast<uint16_t>(hardwareType), static_cast<uint8_t>(packetType), static_cast<uint8_t>(hardware.length) });
            return std::ranges::copy(hardware.span(), packet.sll_addr).out;
        }
        case AF_CAN: {
            EncodedPath interface;
            Masked<uint64_t> name;
            TRY_KEEPING(protocol == CAN_ISOTP ? parseAddress(caller, "AF_CAN", "tuple (interface, rx_addr, tx_addr)", value, 3, interface, a, b) : protocol == CAN_J1939 ? parseAddress(caller, "AF_CAN", "tuple (interface, name, pgn, addr)", value, 4, interface, name, a, b)
                : protocol == CAN_RAW || protocol == CAN_BCM ? parseAddress(caller, "AF_CAN", "tuple (interface, )", value, 1, interface) : raise(ty().OSError, "%s(): unsupported CAN protocol", caller));
            TRY(interface.bytes->size() >= IFNAMSIZ ? raise(ty().OSError, "AF_CAN interface name too long") : !*interface || (can.can_ifindex = if_nametoindex(interface)) || osError());
            can.can_addr.tp = { a, b };
            if (protocol == CAN_J1939)
                can.can_addr.j1939 = { name, a, static_cast<uint8_t>(b) };
            return size = sizeof(can);
        }
        case AF_ALG: {
            CString type, name;
            TRY(parseAddress(caller, "AF_ALG", "tuple (type, name[, feat[, mask]])", value, 2, type, name, a, b));
            TRY(type.length() >= sizeof(algorithm.salg_type) ? valueError("AF_ALG type too long.") : name.length() < sizeof(algorithm.salg_name) || valueError("AF_ALG name too long."));
            return assign(sockaddr_alg { AF_ALG, { }, a & 0xffff, b & 0xffff }) && memcpy(algorithm.salg_type, type, type.length()) && memcpy(algorithm.salg_name, name, name.length());
        }
#elif OS(DARWIN)
        case PF_SYSTEM: {
            TRY(protocol == SYSPROTO_CONTROL || raise(ty().OSError, "%s(): unsupported PF_SYSTEM protocol", caller));
            if (ctl_info info { }; isStr(value)) {
                PyBytes* name = TRY(fsConvert(value));
                TRY(name->size() > std::ssize(info.ctl_name) ? valueError("provided string is too long") : !ioctl(fd, CTLIOCGINFO, (memcpy(info.ctl_name, name->data(), name->size()), &info)) || raise(ty().OSError, "cannot find kernel control with provided name"));
                a = info.ctl_id;
            } else
                TRY(parseAddress(caller, "", "", value, 2, a, b) || (clearError(), typeError("%s(): PF_SYSTEM address must be a str or a pair (id, unit)", caller)));
            return assign(sockaddr_ctl { 0, AF_SYSTEM, AF_SYS_CONTROL, a, b });
        }
#endif
        }
        return raise(ty().OSError, "%s(): bad family", caller);
    }
    bool assign(const auto& address) { return memcpy(&any, &address, size = sizeof(address)); }
    JSValue describe([[maybe_unused]] int protocol)
    {
        [[maybe_unused]] char name[IF_NAMESIZE];
        [[maybe_unused]] auto* words = reinterpret_cast<uint32_t*>(&any);
        switch (size ? any.sa_family : -1) {
        case -1: return None;
        case AF_INET: return tupleOf(presentation(AF_INET, &v4.sin_addr), pyInt(ntohs(v4.sin_port)));
        case AF_INET6: return tupleOf(presentation(AF_INET6, &v6.sin6_addr), pyInt(ntohs(v6.sin6_port)), pyInt(ntohl(v6.sin6_flowinfo)), pyInt(v6.sin6_scope_id));
        case AF_UNIX: return AF_ALG > 0 && size > 2 && !*local.sun_path ? JSValue(newBytes(std::string_view(local.sun_path, size - 2))) : fsDecode(local.sun_path);
#if OS(LINUX)
        case AF_NETLINK: case AF_QIPCRTR: return tupleOf(pyInt(words[1]), pyInt(words[2]));
        case AF_VSOCK: return tupleOf(pyInt(words[2]), pyInt(words[1]));
        case AF_TIPC: {
            int kind = any.sa_data[0];
            return tupleOf(pyInt(kind), pyInt(words[1 + (kind == TIPC_ADDR_ID)]), pyInt(words[2 - (kind == TIPC_ADDR_ID)]), pyInt(kind == TIPC_ADDR_ID ? 0 : words[4 - kind]), pyInt(any.sa_data[1]));
        }
        case AF_PACKET:
            return tupleOf(newStr(if_indextoname(packet.sll_ifindex, name) ?: ""), pyInt(ntohs(packet.sll_protocol)), pyInt(packet.sll_pkttype), pyInt(packet.sll_hatype), newBytes(Bytes(packet.sll_addr, packet.sll_halen)));
        case AF_CAN: {
            JSValue interface = fsDecode(if_indextoname(can.can_ifindex, name) ?: "");
            return protocol == CAN_ISOTP ? tupleOf(interface, pyInt(can.can_addr.tp.rx_id), pyInt(can.can_addr.tp.tx_id))
                : protocol == CAN_J1939 ? tupleOf(interface, pyInt(can.can_addr.j1939.name), pyInt(can.can_addr.j1939.pgn), pyInt(can.can_addr.j1939.addr)) : tupleOf(interface);
        }
        case AF_ALG: return tupleOf(newStr(byteCast<char>(+algorithm.salg_type)), newStr(byteCast<char>(+algorithm.salg_name)), pyInt(algorithm.salg_feat), pyInt(algorithm.salg_mask));
#elif OS(DARWIN)
        case PF_SYSTEM: return protocol == SYSPROTO_CONTROL ? tupleOf(pyInt(words[1]), pyInt(words[2])) : valueError("Invalid address type");
#endif
        }
        return tupleOf(pyInt(any.sa_family), newBytes(asByteSpan(any.sa_data)));
    }
    union {
        sockaddr_storage storage { };
        sockaddr any;
        sockaddr_in v4;
        sockaddr_in6 v6;
        sockaddr_un local;
#if OS(LINUX)
        sockaddr_ll packet;
        sockaddr_can can;
        sockaddr_alg algorithm;
#endif
    };
    socklen_t size { sizeof(storage) };
};

// socket

PY_STATIC(defaultTimeout)
static std::optional<Nanoseconds> toSocketTimeout(JSValue value)
{
    Nanoseconds timeout = isNone(value) ? -1 : TRY(timeFromSeconds(value));
    return timeout >= 0 || isNone(value) ? std::optional(timeout) : valueError("Timeout value out of range");
}
static JSValue describeTimeout(Nanoseconds timeout) { return timeout < 0 ? None : pyFloat(timeToSeconds(timeout)); }

bool PySocket::initialize(int file, int givenFamily, int givenType, int givenProtocol)
{
    std::tie(fd, family, type, protocol) = std::tuple { file, givenFamily, givenType & 0xff, givenProtocol };
    timeout = givenType & ~(0xff | SOCK_CLOEXEC) ? 0 : *toSocketTimeout(orNone(defaultTimeout()));
    return timeout < 0 || setBlocking(fd, false);
}
Truth PySocket::wait(short events, const Deadline& deadline)
{
    pollfd file { fd, events };
    int result = fd < 0 ? 1 : TRY(retryingCall([&] { return poll(&file, 1, inMilliseconds(deadline)); }));
    return result < 0 ? osError() : Truth(result);
}
static Size transfer(PySocket* self, short events, const auto& function, std::optional<Deadline> deadline = { })
{
    while (true) {
        if (ssize result = TRY(retryingCall(function)); result >= 0 || self->timeout <= 0 || errno != EAGAIN)
            return result < 0 ? osError() : Size(result);
        TRY(TRY(self->wait(events, deadline ? *deadline : deadline.emplace(self->timeout))) || raise(ty().TimeoutError, "timed out"));
    }
}
static std::optional<Address> addressFor(PySocket* self, JSValue value, const char* caller, const char* event)
{
    Address address;
    TRY(address.set(self->fd, self->family, self->protocol, value, caller) && AUDIT(event, self, value));
    return address;
}
static std::optional<int> option(int fd, int level, int name)
{
    uint64_t value = 0;
    socklen_t size = sizeof(value);
    return getsockopt(fd, level, name, &value, &size) ? osError() : std::optional<int>(value);
}

PY_TYPE(socket, "_socket.socket", PySocket, object)
PyType* PySocket::pythonType() { return TYPE(socket); }
MEMBER(socket, family, family)
MEMBER(socket, type, type)
MEMBER(socket, proto, protocol)
INIT(socket, "(family=-1, type=-1, proto=-1, fileno=None)")(PySocket* self, int family, int type, int protocol, JSValue file)
{
    TRY(AUDIT("socket.__new__", self, pyInt(family), pyInt(type), pyInt(protocol)));
    if (isNone(file)) {
        int fd = TRY(retryingCall([&] { return socket(family = family == -1 ? AF_INET : family, (type = type == -1 ? SOCK_STREAM : type) | SOCK_CLOEXEC, protocol += protocol == -1); }));
        return fd < 0 ? osError() : self->initialize(fd, family, type, protocol) && (!isDarwin() || setInheritable(fd, false));
    }
    int fd = TRY(toInt64(file));
    Address address;
    TRY(fd < 0 ? valueError("negative file descriptor") : !getsockname(fd, &address.any, &address.size) || (family != -1 && errno != EBADF && errno != ENOTSOCK) || osError());
#ifdef SO_PROTOCOL
    protocol = protocol == -1 ? TRY(option(fd, SOL_SOCKET, SO_PROTOCOL)) : protocol;
#endif
    return self->initialize(fd, family == -1 ? address.any.sa_family : family, type == -1 ? TRY(option(fd, SOL_SOCKET, SO_TYPE)) : type, protocol + (protocol == -1));
}
SLOT(socket, tp_repr)(PySocket* self) { return format("<socket object, fd=%d, family=%d, type=%d, proto=%d>", self->fd, self->family, self->type, self->protocol); }
SLOT(socket, tp_finalize)(PySocket* self)
{
    if (ErrorSaver saver; self->fd != -1 && !warn(ty().ResourceWarning, format("unclosed %R", self), 1, self) && errorMatches(ty().Warning))
        reportUnraisable("Exception ignored while finalizing socket %R", self);
    close(std::exchange(self->fd, -1));
}
DEF(sockets, close)(long fd) { return allowingThreads([&] { return close(fd); }) && errno != ECONNRESET ? osError() : None; }
DEF(socket, close)(PySocket* self) { return self->fd == -1 ? None : sockets_close(std::exchange(self->fd, -1)); }
DEF(socket, detach)(PySocket* self) { return pyInt(std::exchange(self->fd, -1)); }
DEF(socket, fileno)(PySocket* self) { return pyInt(self->fd); }
DEF(socket, _accept)(PySocket* self)
{
    Address address;
    address.size *= TRY(hasAddresses(self->family)) && self->family != AF_ALG;
    int fd = TRY(transfer(self, POLLIN, [&] { return accept4(self->fd, address.size ? &address.any : nullptr, address.size ? &address.size : nullptr, SOCK_CLOEXEC); }));
    return !isDarwin() || setInheritable(fd, false) ? tupleOf(pyInt(fd), address.describe(self->protocol)) : nullptr;
}
DEF(socket, bind)(PySocket* self, JSValue value)
{
    Address address = TRY(addressFor(self, value, "bind", "socket.bind"));
    return noneOrError(bind(self->fd, &address.any, address.size));
}
static std::optional<int> connectTo(PySocket* self, JSValue value, const char* caller, bool& hasTimedOut)
{
    Address address = TRY(addressFor(self, value, caller, "socket.connect"));
    int error = allowingThreads([&] { return connect(self->fd, &address.any, address.size); }) ? errno : 0;
    if (error == EINTR ? TRY(checkSignals()) && self->timeout : error == EINPROGRESS && self->timeout > 0)
        return (hasTimedOut = !TRY(self->wait(POLLOUT | POLLERR, self->timeout))) ? EWOULDBLOCK : option(self->fd, SOL_SOCKET, SO_ERROR);
    return error;
}
DEF(socket, connect)(PySocket* self, JSValue address)
{
    bool hasTimedOut = false;
    errno = TRY(connectTo(self, address, "connect", hasTimedOut));
    return hasTimedOut ? raise(ty().TimeoutError, "timed out") : noneOrError(-errno);
}
DEF(socket, connect_ex)(PySocket* self, JSValue address)
{
    bool hasTimedOut;
    return pyInt(TRY(connectTo(self, address, "connect_ex", hasTimedOut)));
}
static JSValue nameOf(PySocket* self, int (*function)(int, sockaddr*, socklen_t*))
{
    Address address;
    return TRY(hasAddresses(self->family)) && function(self->fd, &address.any, &address.size) ? osError() : address.describe(self->protocol);
}
DEF(socket, getpeername)(PySocket* self) { return nameOf(self, getpeername); }
DEF(socket, getsockname)(PySocket* self) { return nameOf(self, getsockname); }
DEF(socket, getsockopt, "(level, option, buffersize=0, /)")(PySocket* self, int level, int name, int length)
{
    if (!length)
        return pyInt(TRY(option(self->fd, level, name)));
    PyBytes* result = TRY(self->family == AF_VSOCK ? raise(ty().OSError, "getsockopt string buffer not allowed") : isValidIndex(length, 1025) ? newBytes(length) : raise(ty().OSError, "getsockopt buflen out of range"));
    return getsockopt(self->fd, level, name, result->data(), reinterpret_cast<socklen_t*>(&length)) ? osError() : result->shrink(length);
}
DEF(socket, setsockopt, "(level, option, value, optlen=<unrepresentable>, /)")(PySocket* self, int level, int name, JSValue value, Opt<Masked<unsigned>> length)
{
    if (isNone(value) == !length)
        return typeError(length ? "setsockopt() only takes 4 arguments when the third argument is None (got %T)" : "setsockopt() requires 4 arguments when the third argument is None", value);
    if (bool isWide = self->family == AF_VSOCK; isWide || hasIndex(value)) {
        uint64_t number = isWide ? TRY(toUInt64Masked(value)) : TRY(toCInt(value));
        return noneOrError(setsockopt(self->fd, level, name, &number, 4 << isWide));
    }
    Buffer buffer;
    TRY(length || (hasBuffer(value) ? buffer.acquire(value) : typeError("socket option should be int, bytes-like object or None (got %T)", value)));
    return noneOrError(setsockopt(self->fd, level, name, buffer.data, length ? +*length : buffer.length));
}
DEF(socket, listen, "(backlog=128, /)")(PySocket* self, int backlog) { return noneOrError(listen(self->fd, std::max(backlog, 0))); }
DEF(socket, shutdown)(PySocket* self, int how) { return noneOrError(shutdown(self->fd, how)); }
DEF(socket, setblocking)(PySocket* self, bool blocks) { return noneIf(setBlocking(self->fd, self->timeout = -blocks)); }
DEF(socket, getblocking)(PySocket* self) { return pyBool(!!self->timeout); }
DEF(socket, settimeout)(PySocket* self, JSValue value) { return noneIf(setBlocking(self->fd, (self->timeout = TRY(toSocketTimeout(value))) < 0)); }
DEF(socket, gettimeout)(PySocket* self) { return describeTimeout(self->timeout); }
USE_GETSET(socket, timeout, adaptGetter<socket_gettimeout>, nullptr)

static Size receive(PySocket* self, uint8_t* data, ssize size, int flags, Address* from = nullptr)
{
    TRY(!from || hasAddresses(self->family));
    return size || from ? transfer(self, POLLIN, [&] { return recvfrom(self->fd, data, size, flags, from ? &from->any : nullptr, from ? &from->size : nullptr); }) : 0;
}
static JSValue receiveBytes(PySocket* self, ssize size, int flags, Address* from)
{
    PyBytes* result = TRY(size < 0 ? valueError("negative buffersize in recv%s", from ? "from" : "") : newBytes(size));
    return result->shrink(TRY(receive(self, result->data(), size, flags, from)));
}
static JSValue receiveInto(PySocket* self, Buffer& buffer, ssize size, int flags, Address* from)
{
    if (!isValidIndex(size, buffer.length + 1))
        return valueError(size < 0 ? "negative buffersize in recv%s_into" : from ? "nbytes is greater than the length of the buffer" : "buffer too small for requested bytes", from ? "from" : "");
    return pyInt(receive(self, buffer.data, size ?: buffer.length, flags, from));
}
static JSValue withSender(PySocket* self, const auto& function)
{
    Address from;
    JSValue result = TRY(function(&from));
    return tupleOf(result, from.describe(self->protocol));
}
DEF(socket, recv, "(buffersize, flags=0, /)")(PySocket* self, ssize size, int flags) { return receiveBytes(self, size, flags, nullptr); }
DEF(socket, recv_into, "(buffer, nbytes=0, flags=0)")(PySocket* self, WritableBuffer& buffer, ssize size, int flags) { return receiveInto(self, buffer, size, flags, nullptr); }
DEF(socket, recvfrom, "(buffersize, flags=0, /)")(PySocket* self, ssize size, int flags) { return withSender(self, std::bind_front(receiveBytes, self, size, flags)); }
DEF(socket, recvfrom_into, "(buffer, nbytes=0, flags=0)")(PySocket* self, WritableBuffer& buffer, ssize size, int flags) { return withSender(self, std::bind_front(receiveInto, self, std::ref(buffer), size, flags)); }
static PyTuple* receiveMessage(PySocket* self, std::span<iovec> vectors, ssize controlSize, int flags)
{
    Address from;
    TRY(hasAddresses(self->family));
    PyBytes* control = TRY(isValidIndex(controlSize, INT_MAX + 1LL) ? newBytes(controlSize) : valueError("invalid ancillary data buffer length"));
    msghdr message { .msg_name = &from.any, .msg_namelen = from.size, .msg_iov = vectors.data(), .msg_control = control->data() };
    message.msg_iovlen = vectors.size();
    message.msg_controllen = controlSize;
    ssize size = TRY(transfer(self, POLLIN, [&] { return recvmsg(self->fd, &message, flags); }));
    PyList* items = newList();
    for (cmsghdr* item = CMSG_FIRSTHDR(&message); item; item = CMSG_NXTHDR(&message, item)) {
        ssize claimed = item->cmsg_len - CMSG_LEN(0), available = control->data() + message.msg_controllen - CMSG_DATA(item);
        TRY(isValidIndex(claimed, available + 1) || warn(ty().RuntimeWarning, STR("received malformed or improperly-truncated ancillary data")));
        TRY(claimed < 0 || items->append(tupleOf(pyInt(item->cmsg_level), pyInt(item->cmsg_type), newBytes(Bytes(CMSG_DATA(item), std::min(claimed, available))))));
    }
    from.size = message.msg_namelen;
    return tupleOf(pyInt(size), items, pyInt(message.msg_flags), from.describe(self->protocol));
}
DEF(socket, recvmsg, "(bufsize, ancbufsize=0, flags=0, /)")(PySocket* self, ssize size, ssize controlSize, int flags)
{
    PyBytes* data = TRY(size < 0 ? valueError("negative buffer size in recvmsg()") : newBytes(size));
    iovec vector { data->data(), static_cast<size_t>(size) };
    PyTuple* result = TRY(receiveMessage(self, { &vector, 1 }, controlSize, flags));
    result->set(0, data->shrink(std::min<ssize>(size, smallIntValue(result->at(0)))));
    return result;
}
DEF(socket, recvmsg_into, "(buffers, ancbufsize=0, flags=0, /)")(PySocket* self, JSValue iterable, ssize controlSize, int flags)
{
    BufferList buffers;
    for (JSValue item : *TRY(toTuple(iterable, "recvmsg_into() argument 1 must be an iterable")))
        TRY(buffers.append(item, PyBUF_WRITABLE) || typeError("recvmsg_into() argument 1 must be an iterable of single-segment read-write buffers"));
    return receiveMessage(self, buffers.vectors.mutableSpan(), controlSize, flags);
}
DEF(socket, send)(PySocket* self, Buffer& data, int flags) { return pyInt(transfer(self, POLLOUT, [&] { return send(self->fd, data.data, data.length, flags); })); }
DEF(socket, sendall)(PySocket* self, Buffer& data, int flags)
{
    Deadline deadline = self->timeout;
    Bytes rest = data.span();
    do
        skip(rest, TRY(transfer(self, POLLOUT, [&] { return send(self->fd, rest.data(), rest.size(), flags); }, deadline)));
    while (TRY(checkSignals()) && !rest.empty());
    return None;
}
DEF(socket, sendto, "(*args)")(PySocket* self, Values args)
{
    Buffer data;
    int flags = 0;
    TRY(args.size() / 2 == 1 ? parseTuple("sendto", args.first(args.size() - 1), 1, data, flags) : typeError("sendto() takes 2 or 3 arguments (%zd given)", args.size()));
    Address address = TRY(addressFor(self, args.back(), "sendto", "socket.sendto"));
    return pyInt(transfer(self, POLLOUT, [&] { return sendto(self->fd, data.data, data.length, flags, &address.any, address.size); }));
}
DEF(socket, sendmsg)(PySocket* self, JSValue data, JSValue ancillary, int flags, JSValue to)
{
    Address address = isNone(to) && TRY(AUDIT("socket.sendmsg", self, None)) ? Address { .size = 0 } : TRY(addressFor(self, to, "sendmsg", "socket.sendmsg"));
    BufferList buffers;
    for (JSValue item : *TRY(toTuple(data, "sendmsg() argument 1 must be an iterable")))
        TRY(buffers.append(item, PyBUF_SIMPLE));
    std::string control;
    for (JSValue item : *TRY(toTuple(ancillary, "sendmsg() argument 2 must be an iterable"))) {
        cmsghdr header { };
        Buffer payload;
        TRY(parseTuple("[sendmsg() ancillary data items]", TRY(toTuple(item))->span(), 3, header.cmsg_level, header.cmsg_type, payload));
        TRY(payload.length + control.size() < INT_MAX - CMSG_SPACE(1) || raise(ty().OSError, "too much ancillary data"));
        header.cmsg_len = CMSG_LEN(payload.length);
        control.append(textOf(asByteSpan(header))).append(CMSG_LEN(0) - sizeof(header), 0).append(textOf(payload.span())).append(CMSG_SPACE(payload.length) - header.cmsg_len, 0);
    }
    msghdr message { .msg_name = address.size ? &address.any : nullptr, .msg_namelen = address.size, .msg_iov = buffers.vectors.mutableSpan().data(), .msg_control = control.empty() ? nullptr : control.data() };
    message.msg_iovlen = buffers.vectors.size();
    message.msg_controllen = control.size();
    return pyInt(transfer(self, POLLOUT, [&] { return sendmsg(self->fd, &message, flags); }));
}
#if OS(LINUX)
struct AlgorithmSocket : PySocket { };
template<> bool checkSelf<AlgorithmSocket*>(JSValue self) { return as<PySocket>(self)->family == AF_ALG || raise(ty().OSError, "algset is only supported for AF_ALG"); }
DEF(socket, sendmsg_afalg, "(msg=(), *, op=-1, iv=b'', assoclen=<unrepresentable>, flags=0)")(AlgorithmSocket* self, JSValue data, int operation, Buffer& vector, Opt<int> associatedLength, int flags)
{
    TRY(operation < 0 ? typeError("Invalid or missing argument 'op'") : associatedLength.value_or(0) >= 0 || typeError("assoclen must be positive"));
    PyList* ancillary = newList();
    auto add = [&](int type, int number, Bytes rest = { }) { return ancillary->append(tupleOf(pyInt(SOL_ALG), pyInt(type), newBytes(std::string(textOf(asByteSpan(number))).append(textOf(rest))))); };
    TRY(add(ALG_SET_OP, operation) && (!vector || add(ALG_SET_IV, vector.length, vector.span())) && (!associatedLength || add(ALG_SET_AEAD_ASSOCLEN, *associatedLength)));
    return socket_sendmsg(self, data, ancillary, flags, None);
}
#endif

PY_MACROS(addSocketConstants, AF_UNSPEC, AF_INET, AF_UNIX, AF_AX25, AF_IPX, AF_APPLETALK, AF_NETROM, AF_BRIDGE, AF_ATMPVC, AF_ALG, AF_X25, AF_INET6, AF_ROSE, AF_DECnet, AF_NETBEUI, AF_SECURITY, AF_KEY,
    AF_NETLINK, NETLINK_ROUTE, NETLINK_USERSOCK, NETLINK_FIREWALL, NETLINK_NFLOG, NETLINK_XFRM, NETLINK_IP6_FW, NETLINK_DNRTMSG, NETLINK_CRYPTO, AF_QIPCRTR, AF_VSOCK, SO_VM_SOCKETS_BUFFER_SIZE,
    SO_VM_SOCKETS_BUFFER_MIN_SIZE, SO_VM_SOCKETS_BUFFER_MAX_SIZE, VMADDR_CID_ANY, VMADDR_PORT_ANY, VMADDR_CID_LOCAL, VMADDR_CID_HOST, VM_SOCKETS_INVALID_VERSION, IOCTL_VM_SOCKETS_GET_LOCAL_CID, AF_ROUTE,
    AF_ASH, AF_ECONET, AF_ATMSVC, AF_SNA, AF_IRDA, AF_PPPOX, AF_WANPIPE, AF_LLC, AF_CAN, PF_CAN, AF_RDS, PF_RDS, AF_PACKET, PF_PACKET, PACKET_HOST, PACKET_BROADCAST, PACKET_MULTICAST, PACKET_OTHERHOST,
    PACKET_OUTGOING, PACKET_LOOPBACK, PACKET_FASTROUTE, AF_TIPC, TIPC_ADDR_NAMESEQ, TIPC_ADDR_NAME, TIPC_ADDR_ID, TIPC_ZONE_SCOPE, SOL_TIPC, TIPC_IMPORTANCE, TIPC_SRC_DROPPABLE, TIPC_DEST_DROPPABLE,
    TIPC_CONN_TIMEOUT, TIPC_LOW_IMPORTANCE, TIPC_MEDIUM_IMPORTANCE, TIPC_HIGH_IMPORTANCE, TIPC_CRITICAL_IMPORTANCE, TIPC_SUB_PORTS, TIPC_SUB_SERVICE, TIPC_SUB_CANCEL, TIPC_WAIT_FOREVER, TIPC_PUBLISHED,
    TIPC_WITHDRAWN, TIPC_SUBSCR_TIMEOUT, TIPC_CFG_SRV, TIPC_TOP_SRV, ALG_SET_KEY, ALG_SET_IV, ALG_SET_OP, ALG_SET_AEAD_ASSOCLEN, ALG_SET_AEAD_AUTHSIZE, ALG_OP_DECRYPT, ALG_OP_ENCRYPT, ETHERTYPE_ARP,
    ETHERTYPE_IP, ETHERTYPE_IPV6, ETHERTYPE_VLAN, ETH_P_ALL, SOCK_STREAM, SOCK_DGRAM, SOCK_RAW, SOCK_SEQPACKET, SOCK_RDM, SOCK_CLOEXEC, SOCK_NONBLOCK, SO_DEBUG, SO_ACCEPTCONN, SO_REUSEADDR, SO_INCOMING_CPU,
    SO_KEEPALIVE, SO_DONTROUTE, SO_BROADCAST, SO_LINGER, SO_OOBINLINE, SO_REUSEPORT, SO_SNDBUF, SO_RCVBUF, SO_SNDLOWAT, SO_RCVLOWAT, SO_SNDTIMEO, SO_RCVTIMEO, SO_ERROR, SO_TYPE, SO_PASSCRED, SO_PEERCRED,
    SO_PASSSEC, SO_PEERSEC, SO_BINDTODEVICE, SO_BINDTOIFINDEX, SO_PRIORITY, SO_MARK, SO_DOMAIN, SO_PROTOCOL, SOMAXCONN, SCM_RIGHTS, SCM_CREDENTIALS, MSG_OOB, MSG_PEEK, MSG_DONTROUTE, MSG_DONTWAIT, MSG_EOR,
    MSG_TRUNC, MSG_CTRUNC, MSG_WAITALL, MSG_NOSIGNAL, MSG_CMSG_CLOEXEC, MSG_ERRQUEUE, MSG_CONFIRM, MSG_MORE, MSG_FASTOPEN, SOL_SOCKET, SOL_IP, SOL_TCP, SOL_CAN_BASE, SOL_CAN_RAW, CAN_RAW, CAN_EFF_FLAG,
    CAN_RTR_FLAG, CAN_ERR_FLAG, CAN_SFF_MASK, CAN_EFF_MASK, CAN_ERR_MASK, CAN_ISOTP, CAN_J1939, CAN_BCM, J1939_MAX_UNICAST_ADDR, J1939_IDLE_ADDR, J1939_NO_ADDR, J1939_NO_NAME, J1939_PGN_REQUEST,
    J1939_PGN_ADDRESS_CLAIMED, J1939_PGN_ADDRESS_COMMANDED, J1939_PGN_PDU1_MAX, J1939_PGN_MAX, J1939_NO_PGN, J1939_FILTER_MAX, SOL_CAN_ISOTP, CAN_ISOTP_OPTS, CAN_ISOTP_RECV_FC, CAN_ISOTP_TX_STMIN,
    CAN_ISOTP_RX_STMIN, CAN_ISOTP_LL_OPTS, CAN_ISOTP_LISTEN_MODE, CAN_ISOTP_EXTEND_ADDR, CAN_ISOTP_TX_PADDING, CAN_ISOTP_RX_PADDING, CAN_ISOTP_CHK_PAD_LEN, CAN_ISOTP_CHK_PAD_DATA, CAN_ISOTP_HALF_DUPLEX,
    CAN_ISOTP_FORCE_TXSTMIN, CAN_ISOTP_FORCE_RXSTMIN, CAN_ISOTP_RX_EXT_ADDR, CAN_ISOTP_WAIT_TX_DONE, CAN_ISOTP_SF_BROADCAST, CAN_ISOTP_DEFAULT_FLAGS, CAN_ISOTP_DEFAULT_EXT_ADDRESS,
    CAN_ISOTP_DEFAULT_PAD_CONTENT, CAN_ISOTP_DEFAULT_FRAME_TXTIME, CAN_ISOTP_DEFAULT_RECV_BS, CAN_ISOTP_DEFAULT_RECV_STMIN, CAN_ISOTP_DEFAULT_RECV_WFTMAX, CAN_ISOTP_DEFAULT_LL_MTU, CAN_ISOTP_DEFAULT_LL_TX_DL,
    CAN_ISOTP_DEFAULT_LL_TX_FLAGS, SOL_RDS, SOL_ALG, IPPROTO_IP, IPPROTO_HOPOPTS, IPPROTO_ICMP, IPPROTO_IGMP, IPPROTO_IPV6, IPPROTO_IPIP, IPPROTO_TCP, IPPROTO_EGP, IPPROTO_PUP, IPPROTO_UDP, IPPROTO_UDPLITE,
    IPPROTO_IDP, IPPROTO_TP, IPPROTO_ROUTING, IPPROTO_FRAGMENT, IPPROTO_RSVP, IPPROTO_GRE, IPPROTO_ESP, IPPROTO_AH, IPPROTO_ICMPV6, IPPROTO_NONE, IPPROTO_DSTOPTS, IPPROTO_PIM, IPPROTO_SCTP, IPPROTO_MPTCP,
    IPPROTO_RAW, IPPORT_RESERVED, INADDR_ANY, INADDR_BROADCAST, INADDR_LOOPBACK, INADDR_UNSPEC_GROUP, INADDR_ALLHOSTS_GROUP, INADDR_MAX_LOCAL_GROUP, INADDR_NONE, IP_OPTIONS, IP_HDRINCL, IP_TOS, IP_TTL,
    IP_RECVERR, IP_RECVOPTS, IP_RECVORIGDSTADDR, IP_RECVRETOPTS, IP_RECVTOS, IP_RECVTTL, IP_RETOPTS, IP_MULTICAST_IF, IP_MULTICAST_TTL, IP_MULTICAST_LOOP, IP_ADD_MEMBERSHIP, IP_DROP_MEMBERSHIP,
    IP_DEFAULT_MULTICAST_TTL, IP_DEFAULT_MULTICAST_LOOP, IP_MAX_MEMBERSHIPS, IP_FREEBIND, IP_TRANSPARENT, IP_PKTINFO, IP_BIND_ADDRESS_NO_PORT, IP_UNBLOCK_SOURCE, IP_BLOCK_SOURCE, IP_ADD_SOURCE_MEMBERSHIP,
    IP_DROP_SOURCE_MEMBERSHIP, IPV6_JOIN_GROUP, IPV6_LEAVE_GROUP, IPV6_MULTICAST_HOPS, IPV6_MULTICAST_IF, IPV6_MULTICAST_LOOP, IPV6_UNICAST_HOPS, IPV6_V6ONLY, IPV6_CHECKSUM, IPV6_DONTFRAG, IPV6_DSTOPTS,
    IPV6_HOPLIMIT, IPV6_HDRINCL, IPV6_HOPOPTS, IPV6_NEXTHOP, IPV6_PATHMTU, IPV6_PKTINFO, IPV6_RECVDSTOPTS, IPV6_RECVERR, IPV6_RECVHOPLIMIT, IPV6_RECVHOPOPTS, IPV6_RECVPKTINFO, IPV6_RECVRTHDR, IPV6_RECVTCLASS,
    IPV6_RTHDR, IPV6_RTHDRDSTOPTS, IPV6_RTHDR_TYPE_0, IPV6_RECVPATHMTU, IPV6_TCLASS, TCP_NODELAY, TCP_MAXSEG, TCP_CORK, TCP_KEEPIDLE, TCP_KEEPINTVL, TCP_KEEPCNT, TCP_SYNCNT, TCP_LINGER2, TCP_DEFER_ACCEPT,
    TCP_WINDOW_CLAMP, TCP_INFO, TCP_QUICKACK, TCP_CONGESTION, TCP_MD5SIG, TCP_THIN_LINEAR_TIMEOUTS, TCP_THIN_DUPACK, TCP_USER_TIMEOUT, TCP_REPAIR, TCP_REPAIR_QUEUE, TCP_QUEUE_SEQ, TCP_REPAIR_OPTIONS,
    TCP_FASTOPEN, TCP_TIMESTAMP, TCP_NOTSENT_LOWAT, TCP_CC_INFO, TCP_SAVE_SYN, TCP_SAVED_SYN, TCP_REPAIR_WINDOW, TCP_FASTOPEN_CONNECT, TCP_ULP, TCP_MD5SIG_EXT, TCP_FASTOPEN_KEY, TCP_FASTOPEN_NO_COOKIE,
    TCP_ZEROCOPY_RECEIVE, TCP_INQ, TCP_TX_DELAY, EAI_ADDRFAMILY, EAI_AGAIN, EAI_BADFLAGS, EAI_FAIL, EAI_FAMILY, EAI_MEMORY, EAI_NODATA, EAI_NONAME, EAI_OVERFLOW, EAI_SERVICE, EAI_SOCKTYPE, EAI_SYSTEM,
    AI_PASSIVE, AI_CANONNAME, AI_NUMERICHOST, AI_NUMERICSERV, AI_ALL, AI_ADDRCONFIG, AI_V4MAPPED, NI_MAXHOST, NI_MAXSERV, NI_NOFQDN, NI_NUMERICHOST, NI_NAMEREQD, NI_NUMERICSERV, NI_DGRAM, NI_IDN, SHUT_RD,
    SHUT_WR, SHUT_RDWR, AF_AAL5, AF_LINK, AF_HYPERV, RFCOMM_LM_AUTH, RFCOMM_LM_ENCRYPT, RFCOMM_LM_SECURE, PF_SYSTEM, AF_SYSTEM, PF_DIVERT, AF_DIVERT, SO_EXCLUSIVEADDRUSE, SO_USELOOPBACK, SO_REUSEPORT_LB,
    SO_SETFIB, LOCAL_PEERCRED, SO_USER_COOKIE, SO_RTABLE, LOCAL_CREDS, LOCAL_CREDS_PERSISTENT, SCM_CREDS, SCM_CREDS2, MSG_BTAG, MSG_ETAG, MSG_NOTIFICATION, MSG_EOF, MSG_BCAST, MSG_MCAST, SOL_IPX, SOL_AX25,
    SOL_ATALK, SOL_NETROM, SOL_ROSE, IPPROTO_GGP, IPPROTO_IPV4, IPPROTO_HELLO, IPPROTO_ND, IPPROTO_MOBILE, IPPROTO_XTP, IPPROTO_EON, IPPROTO_IPCOMP, IPPROTO_VRRP, IPPROTO_BIP, IPPROTO_MAX, IPPROTO_ICLFXBM,
    IPPROTO_ST, IPPROTO_CBT, IPPROTO_IGP, IPPROTO_RDP, IPPROTO_PGM, SYSPROTO_CONTROL, IP_RECVDSTADDR, IPV6_USE_MIN_MTU, TCP_KEEPALIVE, TCP_CONNECTION_INFO, IPX_TYPE, EAI_BADHINTS, EAI_PROTOCOL, EAI_MAX,
    AI_MASK, AI_V4MAPPED_CFG, AI_DEFAULT)
PY_MODULE(sockets, "_socket")(PyModule* module)
{
    PyTuple* exported = tupleOf(TYPE(socket), ty().OSError, ty().TimeoutError);
#if OS(LINUX)
    addConstants(module, "TIPC_CLUSTER_SCOPE,TIPC_NODE_SCOPE,ALG_SET_PUBKEY,ALG_OP_SIGN,ALG_OP_VERIFY,SO_ORIGINAL_DST,CAN_RAW_FILTER,CAN_RAW_ERR_FILTER,CAN_RAW_LOOPBACK,CAN_RAW_RECV_OWN_MSGS,"
        "CAN_RAW_FD_FRAMES,CAN_RAW_JOIN_FILTERS,CAN_BCM_TX_SETUP,CAN_BCM_TX_DELETE,CAN_BCM_TX_READ,CAN_BCM_TX_SEND,CAN_BCM_RX_SETUP,CAN_BCM_RX_DELETE,CAN_BCM_RX_READ,CAN_BCM_TX_STATUS,"
        "CAN_BCM_TX_EXPIRED,CAN_BCM_RX_STATUS,CAN_BCM_RX_TIMEOUT,CAN_BCM_RX_CHANGED,CAN_BCM_SETTIMER,CAN_BCM_STARTTIMER,CAN_BCM_TX_COUNTEVT,CAN_BCM_TX_ANNOUNCE,CAN_BCM_TX_CP_CAN_ID,"
        "CAN_BCM_RX_FILTER_ID,CAN_BCM_RX_CHECK_DLC,CAN_BCM_RX_NO_AUTOTIMER,CAN_BCM_RX_ANNOUNCE_RESUME,CAN_BCM_TX_RESET_MULTI_IDX,CAN_BCM_RX_RTR_FRAME,CAN_BCM_CAN_FD_FRAME,SO_J1939_FILTER,"
        "SO_J1939_PROMISC,SO_J1939_SEND_PRIO,SO_J1939_ERRQUEUE,SCM_J1939_DEST_ADDR,SCM_J1939_DEST_NAME,SCM_J1939_PRIO,SCM_J1939_ERRQUEUE,J1939_NLA_PAD,J1939_NLA_BYTES_ACKED,"
        "J1939_EE_INFO_NONE,J1939_EE_INFO_TX_ABORT,UDPLITE_SEND_CSCOV,UDPLITE_RECV_CSCOV",
        { 2, 3, 6, 2, 3, 80, 1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 1, 2, 3, 4, 1, 2, 3, 4, 0, 1, 0, 1, 10, 11 });
#elif OS(FREEBSD)
    addConstants(module, "UDPLITE_SEND_CSCOV,UDPLITE_RECV_CSCOV", { 10, 11 });
#endif
    addConstants(module, "SOL_IP,SOL_TCP,SOL_UDP,IPPORT_USERRESERVED", { 0, 6, 17, 5000 });
    auto* capsule = as<PyCapsule>(newCapsule(nullptr, "_socket.CAPI", exported));
    capsule->willBeUsed = [](PyCapsule* self) {
        static Object types[3];
        self->pointer = std::ranges::copy(*asTuple(self->owner), types).out - 3;
    };
    return module->add("herror", hostErrorType()) && module->add("gaierror", resolverErrorType()) && module->add("error", ty().OSError) && module->add("timeout", ty().TimeoutError) && module->add("SocketType", TYPE(socket))
        && module->add(TYPE(socket)) && module->add("has_ipv6", True) && module->add("CAPI", capsule) && addSocketConstants(module->dict);
}
JSValue newResolverError(JSString* code, JSValue message) { return call(resolverErrorType(), addSocketConstants(newDict())->get(code) ?: pyInt(EAI_NONAME), message); }
static JSValue describeHost(int family, const auto& find)
{
    StaticResult host(find);
    if (!host || host->h_addrtype != family)
        return host ? noneOrError(-(errno = EAFNOSUPPORT)) : raiseObject(hostErrorType(), tupleOf(pyInt(h_errno), decodeLocale(hstrerror(h_errno))));
    PyList* aliases = newList();
    PyList* addresses = newList();
    for (char** alias = host->h_aliases; alias && *alias; ++alias)
        aliases->append(newStr(*alias));
    for (char** address = host->h_addr_list; *address; ++address)
        addresses->append(presentation(family, *address));
    return tupleOf(newStr(host->h_name), aliases, addresses);
}
static HostName lookUp(const char* function, const char* event, const Args& args, Address& address, int family)
{
    HostName name;
    return parseTuple(function, args, 1, name) && AUDIT(event, args[0]) && address.setHost(+name, family) ? name : HostName { };
}
DEF(sockets, gethostbyname)(const Args& args)
{
    Address address;
    return lookUp("gethostbyname", "socket.gethostbyname", args, address, AF_INET).bytes ? presentation(AF_INET, &address.v4.sin_addr) : JSValue();
}
DEF(sockets, gethostbyname_ex)(const Args& args)
{
    Address address;
    return describeHost(AF_INET, std::bind_front(gethostbyname, TRY(lookUp("gethostbyname_ex", "socket.gethostbyname", args, address, AF_INET).bytes)->chars()));
}
DEF(sockets, gethostbyaddr)(const Args& args)
{
    Address address;
    TRY(!!lookUp("gethostbyaddr", "socket.gethostbyaddr", args, address, AF_UNSPEC).bytes);
    return describeHost(address.any.sa_family, [&] { return address.any.sa_family == AF_INET ? gethostbyaddr(&address.v4.sin_addr, 4, AF_INET) : gethostbyaddr(&address.v6.sin6_addr, 16, AF_INET6); });
}
DEF(sockets, gethostname)()
{
    char name[1024] { };
    return TRY(AUDIT("socket.gethostname")) && gethostname(name, sizeof(name) - 1) ? osError() : fsDecode(name);
}
DEF(sockets, sethostname, "(name, /)")(JSValue name)
{
    PyBytes* bytes = isBytes(name) ? asBytesObject(name) : TRY(fsConvert(name));
    return AUDIT("socket.sethostname", bytes) ? noneOrError(sethostname(bytes->chars(), bytes->size())) : JSValue();
}
DEF(sockets, getservbyname, "(servicename, protocolname=<unrepresentable>, /)")(const CString& name, const CString& protocol)
{
    TRY(AUDIT("socket.getservbyname", newStr(name.view()), newStrOrNone(protocol)));
    return pyInt(ntohs(TRY(getservbyname(name, protocol) ?: raise(ty().OSError, "service/proto not found"))->s_port));
}
DEF(sockets, getservbyport, "(port, protocolname=<unrepresentable>, /)")(int port, const CString& protocol)
{
    TRY(isValidIndex(port, 0x10000) ? AUDIT("socket.getservbyport", pyInt(port), newStrOrNone(protocol)) : overflowError("getservbyport: port must be 0-65535."));
    return newStr(TRY(getservbyport(htons(port), protocol) ?: raise(ty().OSError, "port/proto not found"))->s_name);
}
DEF(sockets, getprotobyname, "(name, /)")(const CString& name) { return pyInt(TRY(getprotobyname(name) ?: raise(ty().OSError, "protocol not found"))->p_proto); }
DEF(sockets, dup)(long fd) { return (fd = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0 ? osError() : pyInt(fd); }
DEF(sockets, socketpair, "(family=AF_UNIX, type=SOCK_STREAM, proto=0, /)")(int family, int type, int protocol)
{
    int files[2];
    TRY(!!noneOrError(TRY(retryingCall([&] { return socketpair(family, type | SOCK_CLOEXEC, protocol, files); }))));
    PyTuple* result = tupleOf(TYPE(socket)->allocate(), TYPE(socket)->allocate());
    for (int i : { 0, 1 })
        TRY(as<PySocket>(result->at(i))->initialize(files[i], family, type, protocol) && setInheritable(files[i], false));
    return result;
}
static JSValue swapBytes(JSValue value, int bits)
{
    uint64_t number = TRY(toUnsignedArgument(value, bits == 16 ? "uint16_t" : "uint32_t"));
    return number >> bits ? overflowError("Python int too large for C uint%d_t", bits) : pyInt(std::byteswap(number) >> (64 - bits));
}
DEF(sockets, ntohs)(JSValue value) { return swapBytes(value, 16); }
DEF(sockets, ntohl)(JSValue value) { return swapBytes(value, 32); }
ALIAS(sockets, htons, sockets, ntohs)
ALIAS(sockets, htonl, sockets, ntohl)
DEF(sockets, inet_aton)(const CString& text)
{
    in_addr address;
    return inet_aton(text, &address) ? newBytes(asByteSpan(address)) : raise(ty().OSError, "illegal IP address string passed to inet_aton");
}
DEF(sockets, inet_ntoa)(Buffer& packed) { return packed.length == 4 ? presentation(AF_INET, packed.data) : raise(ty().OSError, "packed IP wrong length for inet_ntoa"); }
DEF(sockets, inet_pton, "(af, ip, /)")(int family, const CString& text)
{
    PyBytes* result = newBytes(family == AF_INET ? 4 : 16);
    int status = inet_pton(family, text, result->data());
    return status > 0 ? result : status ? osError() : raise(ty().OSError, "illegal IP address string passed to inet_pton");
}
DEF(sockets, inet_ntop, "(af, packed_ip, /)")(int family, Buffer& packed)
{
    TRY(family == AF_INET || family == AF_INET6 || valueError("unknown address family %d", family));
    return packed.length == (family == AF_INET ? 4 : 16) ? presentation(family, packed.data) : valueError("invalid length of packed IP address string");
}
DEF(sockets, getaddrinfo, "(host, port, family=0, type=0, proto=0, flags=0)")(JSValue host, JSValue port, int family, int type, int protocol, int flags)
{
    const char* hostText = isNone(host) ? nullptr : TRY(isStr(host) ? encode(host, "idna", nullptr) : isBytes(host) ? asBytesObject(host) : typeError("getaddrinfo() argument 1 must be string or None"))->chars();
    const char* portText = isNone(port) ? nullptr : TRY(hasIndex(port) ? encodeUTF8(TRY(str(TRY(toIndex(port))))) : isStr(port) ? encodeUTF8(port) : isBytes(port) ? asBytesObject(port) : raise(ty().OSError, "Int or String expected"))->chars();
    AddressList list = TRY(AUDIT("socket.getaddrinfo", host, port, pyInt(family), pyInt(type), pyInt(protocol)) ? resolve(hostText, portText, { flags, family, type, protocol }) : nullptr);
    PyList* result = newList();
    for (addrinfo* item = list.get(); item; item = item->ai_next) {
        Address address;
        memcpy(&address.any, item->ai_addr, item->ai_addrlen);
        result->append(tupleOf(pyInt(item->ai_family), pyInt(item->ai_socktype), pyInt(item->ai_protocol), newStr(item->ai_canonname ?: ""), address.describe(protocol)));
    }
    return result;
}
DEF(sockets, getnameinfo, "(sockaddr, flags, /)")(JSValue value, int flags)
{
    CString host;
    int port;
    Masked<unsigned> flow, scope;
    if (!isTuple(value) || !parseTuple(nullptr, asTuple(value)->span(), 2, host, port, flow, scope))
        return !isTuple(value) ? typeError("getnameinfo() argument 1 must be a tuple") : host ? Failure() : typeError("getnameinfo(): illegal sockaddr argument");
    TRY(flow > 0xfffff ? overflowError("getnameinfo(): flowinfo must be 0-1048575.") : AUDIT("socket.getnameinfo", value));
    AddressList list = TRY(resolve(host, std::to_string(port).c_str(), { .ai_flags = AI_NUMERICHOST, .ai_socktype = SOCK_DGRAM }));
    TRY(list->ai_next ? raise(ty().OSError, "sockaddr resolved to multiple addresses") : list->ai_family != AF_INET || asTuple(value)->size() == 2 || raise(ty().OSError, "IPv4 sockaddr must be 2 tuple"));
    if (auto* address = reinterpret_cast<sockaddr_in6*>(list->ai_addr); list->ai_family == AF_INET6)
        std::tie(address->sin6_flowinfo, address->sin6_scope_id) = std::pair { htonl(flow), scope };
    char name[NI_MAXHOST], service[NI_MAXSERV];
    return checkResolver(allowingThreads([&] { return getnameinfo(list->ai_addr, list->ai_addrlen, name, sizeof(name), service, sizeof(service), flags); })) ? tupleOf(newStr(name), newStr(service)) : nullptr;
}
DEF(sockets, getdefaulttimeout)() { return orNone(defaultTimeout()); }
DEF(sockets, setdefaulttimeout)(JSValue value) { return defaultTimeout() = describeTimeout(TRY(toSocketTimeout(value))), None; }
DEF(sockets, if_nameindex)()
{
    auto* interfaces = TRY_OR(return osError(), if_nameindex());
    PyList* result = newList();
    for (auto* item = interfaces; item->if_index; ++item)
        result->append(tupleOf(pyInt(item->if_index), fsDecode(item->if_name)));
    return if_freenameindex(interfaces), result;
}
DEF(sockets, if_nametoindex)(EncodedPath name) { return pyInt(TRY_OR(return osError(), if_nametoindex(name))); }
DEF(sockets, if_indextoname)(unsigned index)
{
    char name[IF_NAMESIZE];
    return if_indextoname(index, name) ? fsDecode(name) : osError();
}
DEF(sockets, CMSG_LEN, "(length, /)")(ssize length) { return isValidIndex(length, INT_MAX - CMSG_LEN(0) + 1) ? pyInt(CMSG_LEN(length)) : overflowError("CMSG_LEN() argument out of range"); }
DEF(sockets, CMSG_SPACE, "(length, /)")(ssize length) { return isValidIndex(length, INT_MAX - CMSG_SPACE(1) + 1) ? pyInt(CMSG_SPACE(length)) : overflowError("CMSG_SPACE() argument out of range"); }

#include "PySocket.inc"

} // namespace JSC::Py
