#ifndef MTP_CHAR_CONTRACT_H
#define MTP_CHAR_CONTRACT_H

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sys/ioctl.h>
#include <sys/types.h>

namespace mtpchar {

constexpr int32_t kSuccess = 0;
constexpr int32_t kNotSupported = -2;
constexpr int32_t kInvalidParam = -3;
constexpr int32_t kInvalidObject = -4;
constexpr int32_t kNoMemory = -6;
constexpr int32_t kTimeout = -7;
constexpr int32_t kThreadCreate = -10;
constexpr int32_t kQueueFull = -15;
constexpr int32_t kBusy = -16;
constexpr int32_t kIoError = -17;
constexpr int32_t kBadFd = -18;
constexpr int32_t kNoPermission = -19;
// Public MTP implementation's HDF_ERROR_ECANCEL, not a successful short transfer.
constexpr int32_t kCancelled = -20;
constexpr int32_t kNoDevice = -202;
constexpr int32_t kNotStarted = -204;
constexpr std::size_t kHeaderBytes = 12;
constexpr std::size_t kReadBytes = 16384;
constexpr std::size_t kMaxEventBytes = 28;

// Explicit ARM64 UAPI padding; these are NOT packed structs or IPC parcels.
struct alignas(8) FileRange {
    int32_t fd = -1;
    uint32_t reserved0 = 0;
    int64_t offset = 0;
    int64_t length = 0;
    uint16_t command = 0;
    uint16_t reserved1 = 0;
    uint32_t transactionId = 0;
};
struct EventRange {
    std::size_t length = 0;
    void *data = nullptr;
};
static_assert(sizeof(void *) == 8, "Only the proved 64-bit UAPI is supported");
static_assert(sizeof(FileRange) == 32 && alignof(FileRange) == 8);
static_assert(offsetof(FileRange, offset) == 8 && offsetof(FileRange, length) == 16);
static_assert(offsetof(FileRange, command) == 24 && offsetof(FileRange, transactionId) == 28);
static_assert(sizeof(EventRange) == 16 && offsetof(EventRange, data) == 8);
constexpr unsigned long kSendFile = _IOW('M', 0, FileRange);
constexpr unsigned long kReceiveFile = _IOW('M', 1, FileRange);
constexpr unsigned long kSendEvent = _IOW('M', 3, EventRange);
constexpr unsigned long kSendFileWithHeader = _IOW('M', 4, FileRange);
static_assert(kSendFile == 0x40204d00UL && kReceiveFile == 0x40204d01UL);
static_assert(kSendEvent == 0x40104d03UL && kSendFileWithHeader == 0x40204d04UL);

struct Header {
    uint32_t length = 0;
    uint16_t type = 0;
    uint16_t command = 0;
    uint32_t transactionId = 0;
};
bool DecodeHeader(const uint8_t *bytes, std::size_t size, Header &header);
std::array<uint8_t, kHeaderBytes> EncodeHeader(const Header &header);
Header FileDataHeader(int64_t fileLength, uint16_t command, uint32_t transactionId);
int32_t StatusFromErrno(int error);

struct SysResult {
    ssize_t value = -1;
    int error = 0;
    static SysResult Ok(ssize_t value) { return {value, 0}; }
    static SysResult Error(int error) { return {-1, error}; }
};
struct Result {
    int32_t status = kSuccess;
    // Read: returned bytes. Write: accepted caller fragment bytes, NOT HDI status.
    // File/event ioctls report status only; their byte count remains zero.
    std::size_t bytes = 0;
    std::size_t wireBytes = 0;
    bool staged = false;
    int systemError = 0;
    static Result Error(int error);
};

enum class Operation { None, Read, Write, FileIoctl, EventIoctl };
enum class CancelAbility { Unsupported, TestOnlyCooperative, ValidatedBackend };
struct Capabilities {
    CancelAbility read = CancelAbility::Unsupported;
    CancelAbility write = CancelAbility::Unsupported;
    CancelAbility fileIoctl = CancelAbility::Unsupported;
    CancelAbility eventIoctl = CancelAbility::Unsupported;
    CancelAbility For(Operation operation) const;
};

// No poll, ppoll, local CANCEL ioctl, signal installation, descriptor creation,
// FUNCTIONFS_NEWFN, UDC control or configuration interfaces exist in this API.
class Syscalls {
public:
    virtual ~Syscalls() = default;
    virtual SysResult Open(const std::string &path) = 0;
    virtual SysResult Dup(int fd) = 0;
    virtual SysResult Close(int fd) = 0;
    virtual SysResult Read(int fd, void *data, std::size_t size) = 0;
    virtual SysResult Write(int fd, const void *data, std::size_t size) = 0;
    virtual SysResult Pwrite(int fd, const void *data, std::size_t size, int64_t offset) = 0;
    virtual SysResult Ioctl(int fd, unsigned long request, void *argument) = 0;
    virtual Capabilities Cancellation() const = 0;
    // A nonblocking request only. Even a zero return does NOT prove syscall exit.
    virtual SysResult RequestCancel(Operation operation, std::thread::native_handle_type worker) = 0;
};

class PosixSyscalls final : public Syscalls {
public:
    SysResult Open(const std::string &path) override;
    SysResult Dup(int fd) override;
    SysResult Close(int fd) override;
    SysResult Read(int fd, void *data, std::size_t size) override;
    SysResult Write(int fd, const void *data, std::size_t size) override;
    SysResult Pwrite(int fd, const void *data, std::size_t size, int64_t offset) override;
    SysResult Ioctl(int fd, unsigned long request, void *argument) override;
    Capabilities Cancellation() const override;
    SysResult RequestCancel(Operation operation, std::thread::native_handle_type worker) override;
};

enum class State { Stopped, Running, Stopping };
enum class FdDelivery {
    BorrowedCaller,       // Core duplicates; NEVER closes the caller's FD.
    TransferredService,   // IPC's received copy is owned/closed by core on all paths.
    Unbound,              // Get(bool)/IPC ownership boundary has not been bound.
};
struct FileSlice {
    int fd = -1;
    int64_t offset = 0;
    int64_t length = 0;
    uint16_t command = 0;
    uint32_t transactionId = 0;
};
struct Limits {
    // Bound allocations while retaining a 32-bit packet length. Larger objects
    // use file ioctls; advertised size alone is never used to preallocate.
    std::size_t maxBufferedContainer = 64U * 1024U * 1024U;
    std::size_t maxQueuedJobs = 8;
};
struct Snapshot {
    State state = State::Stopped;
    Operation active = Operation::None;
    int charFd = -1;
    int activeFileFd = -1;
    bool joined = true;
    bool busyResources = false;
    std::size_t queuedJobs = 0;
    std::size_t pendingWriteBytes = 0;
    bool writePoisoned = false;
};
struct StopReport {
    Result result;
    int32_t cancellationStatus = kSuccess;
    bool joined = false;
    bool busyResources = false;
    bool deadlineExpired = false;
};

// These are the production functions used by the source-level HDI adapter and
// by the host tests. Only Syscalls is substituted in tests, not the core.
class CharCore final {
public:
    explicit CharCore(std::shared_ptr<Syscalls> syscalls,
        std::string devicePath, Limits limits = {});
    // Deliberately blocks for a real join if Stop failed. Retain the object on
    // Stop timeout; destroying it is NOT a bounded cancellation mechanism.
    ~CharCore();
    CharCore(const CharCore &) = delete;
    CharCore &operator=(const CharCore &) = delete;

    Result Start();
    StopReport Stop(std::chrono::milliseconds deadline);
    Snapshot Inspect() const;
    Capabilities Cancellation() const;
    Result Read(std::vector<uint8_t> &data);
    Result Write(const std::vector<uint8_t> &data);
    Result SendFile(const FileSlice &slice, FdDelivery delivery);
    Result ReceiveFile(const FileSlice &slice, FdDelivery delivery);
    // The prefix is PAYLOAD, with the 12-byte header already removed by the
    // caller. Explicit ownership avoids silently losing or double-writing the
    // initial payload returned by Read. The exact IDL wrapper passes no prefix.
    Result ReceiveFileWithInitialPayload(const FileSlice &slice, FdDelivery delivery,
        const std::vector<uint8_t> &payload);
    Result SendEvent(const std::vector<uint8_t> &event);

private:
    class OwnedFd;
    struct Job;
    Result Submit(Operation operation, std::function<Result(int)> action,
        std::shared_ptr<OwnedFd> file = {});
    Result TransferFile(const FileSlice &slice, FdDelivery delivery, bool receive,
        const std::vector<uint8_t> &prefix);
    Result ProcessWrite(int fd, const std::vector<uint8_t> &data);
    void Worker();
    void CancelQueuedLocked();
    Result ReleaseAfterJoin();
    void ClearWrite();

    std::shared_ptr<Syscalls> syscalls_;
    const std::string devicePath_;
    const Limits limits_;
    mutable std::mutex mutex_;
    std::mutex lifecycleMutex_;
    std::condition_variable workCv_;
    std::condition_variable exitCv_;
    std::deque<std::shared_ptr<Job>> jobs_;
    std::thread worker_;
    State state_ = State::Stopped;
    bool stopRequested_ = false;
    bool exited_ = true;
    bool joined_ = true;
    int fd_ = -1;
    Operation active_ = Operation::None;
    int activeFileFd_ = -1;
    int32_t cancellationStatus_ = kSuccess;
    std::vector<uint8_t> writeBuffer_;
    std::atomic<std::size_t> pendingWriteBytes_{0};
    std::atomic<bool> writePoisoned_{false};
};

} // namespace mtpchar
#endif
