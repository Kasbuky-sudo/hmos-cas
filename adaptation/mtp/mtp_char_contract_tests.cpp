#include "mtp_char_contract.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>

using namespace mtpchar;
using namespace std::chrono_literals;
namespace {
#define REQUIRE(x) do { if (!(x)) throw std::runtime_error(std::string(__FILE__) + ":" + \
    std::to_string(__LINE__) + " " #x); } while (false)
#define EQUAL(a, b) REQUIRE((a) == (b))

std::filesystem::path scratch;
struct ReadStep { std::vector<uint8_t> bytes; SysResult result; };
struct IoctlCall { int fd; unsigned long request; FileRange range; std::vector<uint8_t> event; };
struct PwriteCall { int fd; int64_t offset; std::vector<uint8_t> bytes; };

class Fake final : public Syscalls {
public:
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::deque<ReadStep> reads;
    std::deque<SysResult> writesPlan;
    std::deque<SysResult> ioctlsPlan;
    std::deque<SysResult> pwritePlan;
    std::vector<std::size_t> readSizes;
    std::vector<std::vector<uint8_t>> writes;
    std::vector<IoctlCall> ioctls;
    std::vector<PwriteCall> pwrites;
    std::vector<std::pair<int, int>> dups;
    std::vector<int> dupFlags;
    std::vector<Operation> cancelCalls;
    std::map<int, std::size_t> closes;
    std::vector<std::string> trace;
    Capabilities capabilities;
    SysResult openResult = SysResult::Ok(100);
    int dupError = 0;
    int closeError = 0;
    bool realFiles = false;
    bool cancelReleases = false;
    SysResult cancelResult = SysResult::Ok(0);
    std::size_t opens = 0;
    int nextFd = 200;
    Operation blocked = Operation::None;
    bool entered = false;
    bool released = false;
    SysResult blockedResult = SysResult::Error(ECANCELED);

    SysResult Open(const std::string &path) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++opens;
        trace.push_back("open " + path);
        return openResult;
    }
    SysResult Dup(int fd) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (dupError) return SysResult::Error(dupError);
        int out = nextFd++;
        if (realFiles) {
            out = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
            if (out < 0) return SysResult::Error(errno);
        }
        dups.emplace_back(fd, out);
        dupFlags.push_back(realFiles ? ::fcntl(out, F_GETFD) : FD_CLOEXEC);
        trace.push_back("dup");
        return SysResult::Ok(out);
    }
    SysResult Close(int fd) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++closes[fd];
        trace.push_back("close " + std::to_string(fd));
        if (realFiles && fd != 100) {
            const int result = ::close(fd);
            return result < 0 ? SysResult::Error(errno) : SysResult::Ok(result);
        }
        return closeError ? SysResult::Error(closeError) : SysResult::Ok(0);
    }
    SysResult Read(int, void *data, std::size_t size) override
    {
        std::unique_lock<std::mutex> lock(mutex);
        readSizes.push_back(size);
        trace.push_back("read");
        if (blocked == Operation::Read) return Wait(lock);
        if (reads.empty()) return SysResult::Error(EIO);
        auto step = std::move(reads.front());
        reads.pop_front();
        if (step.result.value >= 0) {
            const auto n = std::min(size, std::min(step.bytes.size(), static_cast<std::size_t>(step.result.value)));
            if (n) std::memcpy(data, step.bytes.data(), n);
        }
        return step.result;
    }
    SysResult Write(int, const void *data, std::size_t size) override
    {
        std::unique_lock<std::mutex> lock(mutex);
        const auto *p = static_cast<const uint8_t *>(data);
        writes.emplace_back(p, p + size);
        trace.push_back("write");
        if (blocked == Operation::Write) return Wait(lock);
        if (writesPlan.empty()) return SysResult::Ok(static_cast<ssize_t>(size));
        const auto out = writesPlan.front();
        writesPlan.pop_front();
        return out;
    }
    SysResult Pwrite(int fd, const void *data, std::size_t size, int64_t offset) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto *p = static_cast<const uint8_t *>(data);
        pwrites.push_back({fd, offset, std::vector<uint8_t>(p, p + size)});
        trace.push_back("pwrite");
        if (!pwritePlan.empty()) {
            auto out = pwritePlan.front();
            pwritePlan.pop_front();
            return out;
        }
        if (realFiles) {
            auto out = ::pwrite(fd, data, size, static_cast<off_t>(offset));
            return out < 0 ? SysResult::Error(errno) : SysResult::Ok(out);
        }
        return SysResult::Ok(static_cast<ssize_t>(size));
    }
    SysResult Ioctl(int fd, unsigned long request, void *argument) override
    {
        std::unique_lock<std::mutex> lock(mutex);
        IoctlCall call{fd, request, {}, {}};
        if (request == kSendEvent) {
            const auto *event = static_cast<const EventRange *>(argument);
            const auto *p = static_cast<const uint8_t *>(event->data);
            call.event.assign(p, p + event->length);
        } else {
            call.range = *static_cast<const FileRange *>(argument);
        }
        ioctls.push_back(std::move(call));
        trace.push_back("ioctl");
        const Operation op = request == kSendEvent ? Operation::EventIoctl : Operation::FileIoctl;
        if (blocked == op) return Wait(lock);
        if (ioctlsPlan.empty()) return SysResult::Ok(0);
        auto out = ioctlsPlan.front();
        ioctlsPlan.pop_front();
        return out;
    }
    Capabilities Cancellation() const override
    {
        std::lock_guard<std::mutex> lock(mutex);
        return capabilities;
    }
    SysResult RequestCancel(Operation operation, std::thread::native_handle_type) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        cancelCalls.push_back(operation);
        trace.push_back("cancel request");
        if (cancelReleases && cancelResult.value >= 0) {
            released = true;
            cv.notify_all();
        }
        return cancelResult;
    }
    void Block(Operation op)
    {
        std::lock_guard<std::mutex> lock(mutex);
        blocked = op;
        entered = false;
        released = false;
    }
    void WaitEntered()
    {
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(cv.wait_for(lock, 2s, [this] { return entered; }));
    }
    void Release(SysResult result = SysResult::Error(ECANCELED))
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!released) blockedResult = result;
        released = true;
        cv.notify_all();
    }
    std::size_t CloseCount(int fd)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return closes[fd];
    }
private:
    SysResult Wait(std::unique_lock<std::mutex> &lock)
    {
        entered = true;
        cv.notify_all();
        cv.wait(lock, [this] { return released; });
        trace.push_back("blocked syscall returned");
        return blockedResult;
    }
};
struct ReleaseGuard {
    std::shared_ptr<Fake> fake;
    ~ReleaseGuard() { fake->Release(); }
};
struct Fixture {
    std::shared_ptr<Fake> fake = std::make_shared<Fake>();
    CharCore core;
    explicit Fixture(Limits limits = {}) : core(fake, "synthetic-mtp-endpoint", limits) {}
    void Start() { EQUAL(core.Start().status, kSuccess); }
    void Stop()
    {
        const auto out = core.Stop(1s);
        EQUAL(out.result.status, kSuccess);
        REQUIRE(out.joined);
        REQUIRE(!out.busyResources);
    }
};
std::vector<uint8_t> Container(std::size_t length, uint16_t command = 0x1001,
    uint32_t transaction = 0xdeadbeefU, uint16_t type = 2)
{
    REQUIRE(length >= kHeaderBytes && length <= UINT32_MAX);
    auto header = EncodeHeader({static_cast<uint32_t>(length), type, command, transaction});
    std::vector<uint8_t> out(header.begin(), header.end());
    out.resize(length);
    for (std::size_t i = kHeaderBytes; i < length; ++i) out[i] = static_cast<uint8_t>(i * 37U);
    return out;
}
std::vector<uint8_t> SliceBytes(const std::vector<uint8_t> &data, std::size_t start, std::size_t end)
{
    return {data.begin() + static_cast<std::ptrdiff_t>(start), data.begin() + static_cast<std::ptrdiff_t>(end)};
}
void WaitQueued(CharCore &core, std::size_t count)
{
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < until) {
        if (core.Inspect().queuedJobs == count) return;
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(core.Inspect().queuedJobs == count);
}

void Abi()
{
    EQUAL(sizeof(FileRange), 32U);
    EQUAL(sizeof(EventRange), 16U);
    EQUAL(kSendFile, 0x40204d00UL);
    EQUAL(kReceiveFile, 0x40204d01UL);
    EQUAL(kSendFileWithHeader, 0x40204d04UL);
    EQUAL(kSendEvent, 0x40104d03UL);
    FileRange range;
    range.fd = 0x12345678;
    range.offset = 0x123456789abcdef0LL;
    range.length = 0x1020304050607080LL;
    range.command = 0xabcd;
    range.transactionId = 0x90abcdefU;
    EQUAL(range.reserved0, 0U);
    EQUAL(range.reserved1, 0U);
}
void Header32()
{
    Header h{0xf1234567U, 2, 0x95ab, 0xfedcba98U};
    auto bytes = EncodeHeader(h);
    EQUAL(bytes[0], 0x67);
    EQUAL(bytes[3], 0xf1);
    EQUAL(bytes[6], 0xab);
    EQUAL(bytes[7], 0x95);
    EQUAL(bytes[8], 0x98);
    EQUAL(bytes[11], 0xfe);
    std::array<uint8_t, 13> unaligned{};
    std::copy(bytes.begin(), bytes.end(), unaligned.begin() + 1);
    Header decoded;
    REQUIRE(DecodeHeader(unaligned.data() + 1, 12, decoded));
    EQUAL(decoded.length, h.length);
    EQUAL(decoded.command, h.command);
    EQUAL(decoded.transactionId, h.transactionId);
    REQUIRE(!DecodeHeader(bytes.data(), 11, decoded));
    REQUIRE(!DecodeHeader(nullptr, 12, decoded));
    EQUAL(FileDataHeader(0, 0x1001, UINT32_MAX).length, 12U);
    EQUAL(FileDataHeader(static_cast<int64_t>(UINT32_MAX) - 12, 1, 2).length, UINT32_MAX);
    EQUAL(FileDataHeader(static_cast<int64_t>(UINT32_MAX) + 99, 1, 2).length, UINT32_MAX);
    bool threw = false;
    try { (void)FileDataHeader(std::numeric_limits<int64_t>::max(), 1, 2); }
    catch (const std::invalid_argument &) { threw = true; }
    REQUIRE(threw);
}
void Aggregate()
{
    Fixture f;
    f.Start();
    auto data = Container(32768, 0xbeef, 0x87654321U);
    for (auto ends : std::vector<std::pair<std::size_t, std::size_t>>{{0, 1}, {1, 4}, {4, 12}, {12, 16384}}) {
        auto result = f.core.Write(SliceBytes(data, ends.first, ends.second));
        EQUAL(result.status, 0);
        EQUAL(result.bytes, ends.second - ends.first);
        EQUAL(result.wireBytes, 0U);
        REQUIRE(result.staged);
        REQUIRE(f.fake->writes.empty());
    }
    EQUAL(f.core.Inspect().pendingWriteBytes, 16384U);
    auto final = f.core.Write(SliceBytes(data, 16384, data.size()));
    EQUAL(final.status, 0);
    EQUAL(final.bytes, 16384U);
    EQUAL(final.wireBytes, 32768U);
    REQUIRE(!final.staged);
    EQUAL(f.fake->writes.size(), 1U);
    EQUAL(f.fake->writes.front(), data);
    Header decoded;
    REQUIRE(DecodeHeader(f.fake->writes.front().data(), data.size(), decoded));
    EQUAL(decoded.command, 0xbeef);
    EQUAL(decoded.transactionId, 0x87654321U);
    EQUAL(f.core.Inspect().pendingWriteBytes, 0U);
    f.Stop();
}
void ContainerFailures()
{
    Fixture f({1024, 8});
    f.Start();
    for (uint32_t length : {0U, 11U, 1025U, UINT32_MAX}) {
        auto encoded = EncodeHeader({length, 2, 0x1001, 9});
        EQUAL(f.core.Write({encoded.begin(), encoded.end()}).status, kInvalidParam);
        EQUAL(f.core.Inspect().pendingWriteBytes, 0U);
    }
    auto data = Container(24);
    EQUAL(f.core.Write(SliceBytes(data, 0, 12)).status, 0);
    EQUAL(f.core.Write(std::vector<uint8_t>(13, 0)).status, kInvalidParam);
    EQUAL(f.core.Write(Container(12, 1, 1, 0)).status, kInvalidParam);
    EQUAL(f.core.Write(Container(12, 1, 1, 5)).status, kInvalidParam);
    auto two = Container(12);
    two.insert(two.end(), data.begin(), data.end());
    EQUAL(f.core.Write(two).status, kInvalidParam);
    REQUIRE(f.fake->writes.empty());
    EQUAL(f.core.Write({}).status, 0);
    EQUAL(f.core.Write(Container(12)).status, 0);
    EQUAL(f.fake->writes.size(), 1U);
    f.Stop();
}
void WriteNoRetry()
{
    for (const auto &response : std::vector<SysResult>{SysResult::Ok(0), SysResult::Ok(1),
        SysResult::Error(EINTR), SysResult::Error(ECANCELED), SysResult::Error(EIO)}) {
        Fixture f;
        f.Start();
        f.fake->writesPlan.push_back(response);
        const auto result = f.core.Write(Container(512));
        EQUAL(result.status, response.error == ECANCELED ? kCancelled : kIoError);
        EQUAL(f.fake->writes.size(), 1U);
        REQUIRE(f.core.Inspect().writePoisoned);
        EQUAL(f.core.Write(Container(12)).status, kIoError);
        EQUAL(f.fake->writes.size(), 1U);
        f.Stop();
        f.Start();
        EQUAL(f.core.Write(Container(12)).status, 0);
        f.Stop();
    }
}
void ReadPayload()
{
    Fixture f;
    f.Start();
    auto packet = Container(kReadBytes, 0x100d, 0x10111213U);
    f.fake->reads.push_back({packet, SysResult::Ok(kReadBytes)});
    std::vector<uint8_t> data(999, 0xff);
    auto result = f.core.Read(data);
    EQUAL(result.status, 0);
    EQUAL(result.bytes, kReadBytes);
    EQUAL(f.fake->readSizes, std::vector<std::size_t>{kReadBytes});
    EQUAL(data, packet);
    EQUAL(SliceBytes(data, 12, data.size()), SliceBytes(packet, 12, packet.size()));
    f.Stop();
}
void ReadFailures()
{
    for (auto response : std::vector<SysResult>{SysResult::Error(ECANCELED), SysResult::Error(ENODEV),
        SysResult::Error(EIO), SysResult::Error(EAGAIN), SysResult::Ok(0), SysResult::Ok(kReadBytes + 1)}) {
        Fixture f;
        f.Start();
        f.fake->reads.push_back({{}, response});
        std::vector<uint8_t> data(99, 42);
        const auto result = f.core.Read(data);
        EQUAL(result.status, response.value >= 0 ? kIoError : StatusFromErrno(response.error));
        REQUIRE(data.empty());
        EQUAL(result.bytes, 0U);
        f.Stop();
    }
    Fixture f;
    f.Start();
    f.fake->reads.push_back({{}, SysResult::Error(EINTR)});
    auto packet = Container(19);
    f.fake->reads.push_back({packet, SysResult::Ok(19)});
    std::vector<uint8_t> data;
    EQUAL(f.core.Read(data).status, 0);
    EQUAL(data, packet);
    EQUAL(f.fake->readSizes.size(), 2U);
    f.Stop();
}
void SendFdHeader()
{
    Fixture f;
    f.Start();
    FileSlice slice{70, 0x100000001LL, 0x200000003LL, 0x100d, 0xabcdef12U};
    auto result = f.core.SendFile(slice, FdDelivery::BorrowedCaller);
    EQUAL(result.status, 0);
    EQUAL(result.bytes, 0U);
    EQUAL(f.fake->dups.size(), 1U);
    EQUAL(f.fake->dups[0].first, 70);
    EQUAL(f.fake->ioctls[0].request, kSendFileWithHeader);
    EQUAL(f.fake->ioctls[0].range.fd, f.fake->dups[0].second);
    EQUAL(f.fake->ioctls[0].range.offset, slice.offset);
    EQUAL(f.fake->ioctls[0].range.length, slice.length);
    EQUAL(f.fake->ioctls[0].range.command, slice.command);
    EQUAL(f.fake->ioctls[0].range.transactionId, slice.transactionId);
    EQUAL(f.fake->CloseCount(70), 0U);
    EQUAL(f.fake->CloseCount(f.fake->dups[0].second), 1U);
    slice.command = 0;
    slice.transactionId = 0;
    EQUAL(f.core.SendFile(slice, FdDelivery::BorrowedCaller).status, 0);
    EQUAL(f.fake->ioctls[1].request, kSendFile);
    slice.transactionId = 1;
    EQUAL(f.core.SendFile(slice, FdDelivery::BorrowedCaller).status, 0);
    EQUAL(f.fake->ioctls[2].request, kSendFileWithHeader);
    f.Stop();
}
void ReceiveInitialRealFd()
{
    Fixture f;
    f.fake->realFiles = true;
    f.Start();
    const auto path = scratch / "prefix-payload.bin";
    const int client = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    REQUIRE(client >= 0 && client != 100);
    struct ClientGuard { int fd; ~ClientGuard() { (void)::close(fd); } } guard{client};
    std::array<uint8_t, 64> zeros{};
    EQUAL(::write(client, zeros.data(), zeros.size()), static_cast<ssize_t>(zeros.size()));
    EQUAL(::lseek(client, 3, SEEK_SET), 3);
    auto packet = Container(20, 0x100d, 0x99887766U);
    f.fake->reads.push_back({packet, SysResult::Ok(20)});
    std::vector<uint8_t> initial;
    EQUAL(f.core.Read(initial).status, 0);
    EQUAL(initial, packet);
    auto payload = SliceBytes(initial, 12, initial.size());
    FileSlice slice{client, 5, 10, 0x100d, 0x99887766U};
    EQUAL(f.core.ReceiveFileWithInitialPayload(slice, FdDelivery::BorrowedCaller, payload).status, 0);
    EQUAL(f.fake->pwrites.size(), 1U);
    EQUAL(f.fake->pwrites[0].bytes, payload);
    EQUAL(f.fake->ioctls[0].request, kReceiveFile);
    EQUAL(f.fake->ioctls[0].range.offset, 13);
    EQUAL(f.fake->ioctls[0].range.length, 2);
    EQUAL(::lseek(client, 0, SEEK_CUR), 3);
    REQUIRE(::fcntl(client, F_GETFD) >= 0);
    REQUIRE((f.fake->dupFlags[0] & FD_CLOEXEC) != 0);
    EQUAL(f.fake->CloseCount(client), 0U);
    std::array<uint8_t, 8> restored{};
    EQUAL(::pread(client, restored.data(), restored.size(), 5), 8);
    EQUAL(std::vector<uint8_t>(restored.begin(), restored.end()), payload);
    EQUAL(f.fake->CloseCount(f.fake->dups[0].second), 1U);
    f.Stop();
}
void OwnedDelivery()
{
    for (bool started : {false, true}) {
        for (int error : {0, EIO, ECANCELED}) {
            Fixture f;
            if (started) f.Start();
            f.fake->ioctlsPlan.push_back(error ? SysResult::Error(error) : SysResult::Ok(0));
            FileSlice slice{81, 0, 128, 0, 0};
            auto out = f.core.ReceiveFile(slice, FdDelivery::TransferredService);
            EQUAL(out.status, started ? (error ? StatusFromErrno(error) : 0) : kNotStarted);
            EQUAL(f.fake->CloseCount(81), 1U);
            REQUIRE(f.fake->dups.empty());
            if (started) f.Stop();
        }
    }
    Fixture f;
    f.Start();
    EQUAL(f.core.SendFile({82, -1, 9, 0, 0}, FdDelivery::TransferredService).status, kInvalidParam);
    EQUAL(f.fake->CloseCount(82), 1U);
    EQUAL(f.core.SendFile({83, 0, 9, 0, 0}, FdDelivery::Unbound).status, kNotSupported);
    EQUAL(f.fake->CloseCount(83), 0U);
    f.Stop();
}
void DupFailure()
{
    Fixture f;
    f.Start();
    for (int error : {EBADF, EMFILE, ENOMEM}) {
        f.fake->dupError = error;
        EQUAL(f.core.SendFile({90, 0, 512, 1, 9}, FdDelivery::BorrowedCaller).status, StatusFromErrno(error));
        EQUAL(f.fake->CloseCount(90), 0U);
        REQUIRE(f.fake->ioctls.empty());
    }
    f.Stop();
}
void RangeValidation()
{
    Fixture f;
    f.Start();
    for (auto slice : std::vector<FileSlice>{{-1, 0, 1, 0, 0}, {90, -1, 1, 0, 0}, {90, 0, -1, 0, 0},
        {90, std::numeric_limits<int64_t>::max(), 1, 0, 0},
        {90, 0, std::numeric_limits<int64_t>::max(), 1, 1}}) {
        const auto out = f.core.SendFile(slice, FdDelivery::BorrowedCaller);
        REQUIRE(out.status != 0);
    }
    REQUIRE(f.fake->dups.empty());
    EQUAL(f.core.SendFile({90, 0, 0, 0, 0}, FdDelivery::BorrowedCaller).status, 0);
    REQUIRE(f.fake->ioctls.empty());
    EQUAL(f.core.SendFile({90, 0, 0, 1, 9}, FdDelivery::BorrowedCaller).status, 0);
    EQUAL(f.fake->ioctls.back().request, kSendFileWithHeader);
    EQUAL(f.fake->ioctls.back().range.length, 0);
    EQUAL(f.core.ReceiveFileWithInitialPayload({90, 5, static_cast<int64_t>(UINT32_MAX), 0, 0},
        FdDelivery::BorrowedCaller, {1, 2, 3}).status, 0);
    EQUAL(f.fake->ioctls.back().range.offset, 8);
    EQUAL(f.fake->ioctls.back().range.length, static_cast<int64_t>(UINT32_MAX));
    EQUAL(f.core.ReceiveFileWithInitialPayload({90, 0, 2, 0, 0},
        FdDelivery::BorrowedCaller, {1, 2, 3}).status, kInvalidParam);
    EQUAL(f.core.ReceiveFileWithInitialPayload({90, 0, 3, 0, 0},
        FdDelivery::BorrowedCaller, {1, 2, 3}).status, 0);
    f.Stop();
}
void Events()
{
    Fixture f;
    f.Start();
    EQUAL(f.core.SendEvent({}).status, kInvalidParam);
    EQUAL(f.core.SendEvent(std::vector<uint8_t>(29, 0)).status, kInvalidParam);
    for (std::size_t size : {1U, 12U, 28U}) {
        std::vector<uint8_t> event(size, static_cast<uint8_t>(size));
        EQUAL(f.core.SendEvent(event).status, 0);
        EQUAL(f.fake->ioctls.back().request, kSendEvent);
        EQUAL(f.fake->ioctls.back().event, event);
    }
    f.fake->ioctlsPlan.push_back(SysResult::Error(ECANCELED));
    EQUAL(f.core.SendEvent({1}).status, kCancelled);
    f.fake->ioctlsPlan.push_back(SysResult::Ok(28));
    EQUAL(f.core.SendEvent({1}).status, kIoError);
    f.Stop();
}
void HdiStatus()
{
    Fixture f;
    f.Start();
    auto sent = f.core.Write(Container(512));
    EQUAL(sent.status, 0);
    EQUAL(sent.bytes, 512U);
    REQUIRE(sent.status != static_cast<int32_t>(sent.bytes));
    auto packet = Container(12);
    f.fake->reads.push_back({packet, SysResult::Ok(12)});
    std::vector<uint8_t> read;
    auto got = f.core.Read(read);
    EQUAL(got.status, 0);
    EQUAL(got.bytes, 12U);
    EQUAL(StatusFromErrno(ECANCELED), -20);
    REQUIRE(StatusFromErrno(ECANCELED) != 0);
    f.fake->ioctlsPlan.push_back(SysResult::Ok(128));
    EQUAL(f.core.SendFile({90, 0, 128, 0, 0}, FdDelivery::BorrowedCaller).status, kIoError);
    f.fake->ioctlsPlan.push_back(SysResult::Error(EINTR));
    EQUAL(f.core.SendFile({90, 0, 128, 0, 0}, FdDelivery::BorrowedCaller).status, kIoError);
    EQUAL(f.fake->ioctls.size(), 2U);
    f.Stop();
}
void Lifecycle()
{
    Fixture f;
    f.fake->openResult = SysResult::Error(ENOENT);
    EQUAL(f.core.Start().status, kNoDevice);
    EQUAL(f.core.Inspect().state, State::Stopped);
    f.fake->openResult = SysResult::Ok(100);
    f.Start();
    f.Start();
    EQUAL(f.fake->opens, 2U);
    EQUAL(f.core.Stop(-1ms).result.status, kInvalidParam);
    EQUAL(f.core.Inspect().state, State::Running);
    f.Stop();
    EQUAL(f.fake->CloseCount(100), 1U);
    EQUAL(f.core.Inspect().state, State::Stopped);
    REQUIRE(f.core.Inspect().joined);
    f.Stop();
    EQUAL(f.fake->CloseCount(100), 1U);
    f.Start();
    EQUAL(f.core.Write(Container(12)).status, 0);
    f.Stop();
    EQUAL(f.fake->CloseCount(100), 2U);
}
void ReadStopUnsupported()
{
    Fixture f;
    f.Start();
    f.fake->Block(Operation::Read);
    auto pending = std::async(std::launch::async, [&] { std::vector<uint8_t> data; return f.core.Read(data); });
    ReleaseGuard guard{f.fake};
    f.fake->WaitEntered();
    auto stopped = f.core.Stop(20ms);
    EQUAL(stopped.result.status, kTimeout);
    EQUAL(stopped.cancellationStatus, kNotSupported);
    REQUIRE(stopped.deadlineExpired && stopped.busyResources && !stopped.joined);
    auto snapshot = f.core.Inspect();
    EQUAL(snapshot.state, State::Stopping);
    EQUAL(snapshot.active, Operation::Read);
    EQUAL(snapshot.charFd, 100);
    REQUIRE(!snapshot.joined);
    EQUAL(f.fake->CloseCount(100), 0U);
    REQUIRE(f.fake->cancelCalls.empty());
    EQUAL(f.core.Start().status, kBusy);
    EQUAL(f.core.Write(Container(12)).status, kBusy);
    EQUAL(pending.wait_for(0ms), std::future_status::timeout);
    f.fake->Release();
    EQUAL(pending.get().status, kCancelled);
    f.Stop();
    EQUAL(f.fake->CloseCount(100), 1U);
}
void MockCancelJoin()
{
    Fixture f;
    f.fake->capabilities.read = CancelAbility::TestOnlyCooperative;
    f.fake->cancelReleases = true;
    f.Start();
    f.fake->Block(Operation::Read);
    auto pending = std::async(std::launch::async, [&] { std::vector<uint8_t> data; return f.core.Read(data); });
    ReleaseGuard guard{f.fake};
    f.fake->WaitEntered();
    auto stopped = f.core.Stop(1s);
    EQUAL(stopped.result.status, 0);
    REQUIRE(stopped.joined && !stopped.busyResources);
    EQUAL(stopped.cancellationStatus, 0);
    EQUAL(pending.get().status, kCancelled);
    EQUAL(f.fake->cancelCalls, std::vector<Operation>{Operation::Read});
    EQUAL(f.fake->CloseCount(100), 1U);
    const auto returned = std::find(f.fake->trace.begin(), f.fake->trace.end(), "blocked syscall returned");
    const auto closed = std::find(f.fake->trace.begin(), f.fake->trace.end(), "close 100");
    REQUIRE(returned < closed);
}
void AckNotExit()
{
    Fixture f;
    f.fake->capabilities.read = CancelAbility::TestOnlyCooperative;
    f.Start();
    f.fake->Block(Operation::Read);
    auto pending = std::async(std::launch::async, [&] { std::vector<uint8_t> data; return f.core.Read(data); });
    ReleaseGuard guard{f.fake};
    f.fake->WaitEntered();
    auto stopped = f.core.Stop(20ms);
    EQUAL(stopped.cancellationStatus, 0);
    EQUAL(stopped.result.status, kTimeout);
    REQUIRE(!stopped.joined && stopped.busyResources);
    EQUAL(f.fake->CloseCount(100), 0U);
    EQUAL(pending.wait_for(0ms), std::future_status::timeout);
    f.fake->Release(SysResult::Error(EINTR));
    EQUAL(pending.get().status, kCancelled);
    f.Stop();
}
void FileNotReadSignal()
{
    Fixture f;
    f.fake->capabilities.read = CancelAbility::TestOnlyCooperative;
    f.fake->cancelReleases = true;
    f.Start();
    f.fake->Block(Operation::FileIoctl);
    auto pending = std::async(std::launch::async, [&] {
        return f.core.ReceiveFile({91, 0, 32768, 0, 0}, FdDelivery::BorrowedCaller);
    });
    ReleaseGuard guard{f.fake};
    f.fake->WaitEntered();
    auto stopped = f.core.Stop(20ms);
    EQUAL(stopped.result.status, kTimeout);
    EQUAL(stopped.cancellationStatus, kNotSupported);
    EQUAL(f.core.Inspect().active, Operation::FileIoctl);
    const int duplicate = f.core.Inspect().activeFileFd;
    REQUIRE(duplicate >= 0 && duplicate != 91);
    EQUAL(f.fake->CloseCount(duplicate), 0U);
    EQUAL(f.fake->CloseCount(91), 0U);
    EQUAL(f.fake->CloseCount(100), 0U);
    REQUIRE(f.fake->cancelCalls.empty());
    f.fake->Release(SysResult::Ok(0));
    EQUAL(pending.get().status, 0);
    EQUAL(f.fake->CloseCount(duplicate), 1U);
    f.Stop();
}
void FileCancelStillLive()
{
    for (int error : {0, EOPNOTSUPP}) {
        Fixture f;
        f.fake->capabilities.fileIoctl = CancelAbility::TestOnlyCooperative;
        f.fake->cancelResult = error ? SysResult::Error(error) : SysResult::Ok(0);
        f.Start();
        f.fake->Block(Operation::FileIoctl);
        auto pending = std::async(std::launch::async, [&] {
            return f.core.SendFile({92, 0, 32768, 0x100d, 9}, FdDelivery::TransferredService);
        });
        ReleaseGuard guard{f.fake};
        f.fake->WaitEntered();
        auto stopped = f.core.Stop(20ms);
        EQUAL(stopped.result.status, kTimeout);
        EQUAL(stopped.cancellationStatus, error ? kNotSupported : 0);
        REQUIRE(stopped.busyResources && !stopped.joined);
        EQUAL(f.fake->CloseCount(92), 0U);
        EQUAL(f.fake->CloseCount(100), 0U);
        EQUAL(pending.wait_for(0ms), std::future_status::timeout);
        f.fake->Release(SysResult::Error(ECANCELED));
        EQUAL(pending.get().status, -20);
        EQUAL(f.fake->CloseCount(92), 1U);
        f.Stop();
    }
}
void QueueAndStop()
{
    Fixture f({1024 * 1024, 1});
    f.Start();
    f.fake->Block(Operation::Read);
    auto read = std::async(std::launch::async, [&] { std::vector<uint8_t> data; return f.core.Read(data); });
    ReleaseGuard guard1{f.fake};
    f.fake->WaitEntered();
    auto queued = std::async(std::launch::async, [&] {
        return f.core.SendFile({93, 0, 100, 0, 0}, FdDelivery::TransferredService);
    });
    ReleaseGuard guard2{f.fake};
    WaitQueued(f.core, 1);
    EQUAL(f.core.SendFile({94, 0, 100, 0, 0}, FdDelivery::TransferredService).status, kQueueFull);
    EQUAL(f.fake->CloseCount(94), 1U);
    auto stop = f.core.Stop(20ms);
    EQUAL(stop.result.status, kTimeout);
    EQUAL(queued.get().status, -20);
    EQUAL(f.fake->CloseCount(93), 1U);
    EQUAL(f.fake->CloseCount(100), 0U);
    REQUIRE(f.fake->ioctls.empty());
    EQUAL(f.core.Inspect().queuedJobs, 0U);
    EQUAL(f.core.SendFile({95, 0, 100, 0, 0}, FdDelivery::TransferredService).status, kBusy);
    EQUAL(f.fake->CloseCount(95), 1U);
    f.fake->Release();
    EQUAL(read.get().status, kCancelled);
    f.Stop();
}
void ProductionCapsClosePwrite()
{
    PosixSyscalls posix;
    for (auto op : {Operation::Read, Operation::Write, Operation::FileIoctl, Operation::EventIoctl}) {
        EQUAL(posix.Cancellation().For(op), CancelAbility::Unsupported);
        EQUAL(posix.RequestCancel(op, {}).error, EOPNOTSUPP);
    }
    Fixture f;
    f.Start();
    f.fake->pwritePlan.push_back(SysResult::Ok(0));
    EQUAL(f.core.ReceiveFileWithInitialPayload({90, 0, 10, 0, 0},
        FdDelivery::BorrowedCaller, {1, 2}).status, kIoError);
    REQUIRE(f.fake->ioctls.empty());
    f.fake->pwritePlan.push_back(SysResult::Error(EINTR));
    EQUAL(f.core.ReceiveFileWithInitialPayload({90, 0, 10, 0, 0},
        FdDelivery::BorrowedCaller, {1, 2}).status, kIoError);
    REQUIRE(f.fake->ioctls.empty());
    f.fake->pwritePlan.push_back(SysResult::Ok(1));
    EQUAL(f.core.ReceiveFileWithInitialPayload({90, 5, 10, 0, 0},
        FdDelivery::BorrowedCaller, {1, 2}).status, 0);
    EQUAL(f.fake->ioctls.back().range.offset, 7);
    EQUAL(f.fake->ioctls.back().range.length, 8);
    f.fake->closeError = EINTR;
    const auto stop = f.core.Stop(1s);
    EQUAL(stop.result.status, kIoError);
    REQUIRE(stop.joined);
    EQUAL(f.fake->CloseCount(100), 1U);
    EQUAL(f.core.Inspect().state, State::Stopped);
    EQUAL(f.core.Stop(1s).result.status, 0);
    EQUAL(f.fake->CloseCount(100), 1U);
}
}

int main(int argc, char **argv)
{
    if (argc != 3 || std::string(argv[1]) != "--scratch") {
        std::cerr << "usage: mtp_contract_tests --scratch <fresh-host-output-directory>\n";
        return 2;
    }
    scratch = std::filesystem::absolute(argv[2]);
    if (!std::filesystem::is_directory(scratch)) {
        std::cerr << "scratch directory must already exist\n";
        return 2;
    }
    const std::vector<std::pair<std::string, std::function<void()>>> tests{
        {"arm64_uapi_layout_and_ioctl", Abi},
        {"u32_length_12byte_le_header_command_transaction", Header32},
        {"fragmented_write_aggregates_one_syscall_no_early_zlp", Aggregate},
        {"invalid_container_bounds_overrun_and_recovery", ContainerFailures},
        {"short_interrupted_cancelled_write_no_retry_poison", WriteNoRetry},
        {"read_16k_preserves_header_and_initial_payload", ReadPayload},
        {"read_errno_cancel_eintr_zero_oversize", ReadFailures},
        {"send_file_dup_64bit_range_header_selection", SendFdHeader},
        {"receive_initial_payload_real_fd_dup_cloexec_client_alive", ReceiveInitialRealFd},
        {"service_owned_fd_closes_success_error_validation_stopped", OwnedDelivery},
        {"dup_failure_never_closes_client_fd", DupFailure},
        {"file_range_zero_overflow_negative_unknown_length_sentinel", RangeValidation},
        {"event_1_to_28_bytes_cancel_and_positive_ioctl_failure", Events},
        {"hdi_success_zero_distinct_counts_cancel_minus20", HdiStatus},
        {"start_stop_idempotence_actual_join_restart", Lifecycle},
        {"unsupported_read_stop_timeout_retains_stopping_resources", ReadStopUnsupported},
        {"testonly_mock_cancel_actual_exit_join_before_close", MockCancelJoin},
        {"cancel_ack_without_worker_exit_is_timeout", AckNotExit},
        {"file_ioctl_does_not_inherit_read_signal_capability", FileNotReadSignal},
        {"file_ioctl_mock_cancel_ack_error_without_exit_retains_fds", FileCancelStillLive},
        {"queue_overflow_stop_rejects_jobs_closes_owned_not_active", QueueAndStop},
        {"production_no_cancel_pwrite_error_close_eintr_not_retried", ProductionCapsClosePwrite},
    };
    std::size_t passed = 0;
    std::cout << "1.." << tests.size() << '\n';
    for (std::size_t i = 0; i < tests.size(); ++i) {
        try {
            tests[i].second();
            ++passed;
            std::cout << "ok " << i + 1 << " - " << tests[i].first << std::endl;
        } catch (const std::exception &error) {
            std::cout << "not ok " << i + 1 << " - " << tests[i].first << std::endl;
            std::cerr << error.what() << '\n';
        }
    }
    std::cout << "passed=" << passed << " total=" << tests.size() << '\n';
    std::cout << "mock-only USB syscalls; no device access; production cancellation unsupported\n";
    return passed == tests.size() ? 0 : 1;
}
