#include "mtp_char_contract.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <future>
#include <limits>
#include <new>
#include <stdexcept>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace mtpchar {
namespace {
uint16_t Le16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8U);
}
uint32_t Le32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
        (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}
void Put16(uint8_t *p, uint16_t value)
{
    p[0] = static_cast<uint8_t>(value);
    p[1] = static_cast<uint8_t>(value >> 8U);
}
void Put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i != 4; ++i) {
        p[i] = static_cast<uint8_t>(value >> (8U * i));
    }
}
SysResult Captured(ssize_t value)
{
    const int error = errno;
    return value < 0 ? SysResult::Error(error) : SysResult::Ok(value);
}
Result Status(int32_t status)
{
    Result result;
    result.status = status;
    return result;
}
}

bool DecodeHeader(const uint8_t *bytes, std::size_t size, Header &header)
{
    if (bytes == nullptr || size < kHeaderBytes) {
        return false;
    }
    header = {Le32(bytes), Le16(bytes + 4), Le16(bytes + 6), Le32(bytes + 8)};
    return true;
}
std::array<uint8_t, kHeaderBytes> EncodeHeader(const Header &header)
{
    std::array<uint8_t, kHeaderBytes> bytes{};
    Put32(bytes.data(), header.length);
    Put16(bytes.data() + 4, header.type);
    Put16(bytes.data() + 6, header.command);
    Put32(bytes.data() + 8, header.transactionId);
    return bytes;
}
Header FileDataHeader(int64_t fileLength, uint16_t command, uint32_t transactionId)
{
    if (fileLength < 0 || fileLength > std::numeric_limits<int64_t>::max() -
        static_cast<int64_t>(kHeaderBytes)) {
        throw std::invalid_argument("file length plus header overflows signed 64-bit UAPI");
    }
    const uint64_t total = static_cast<uint64_t>(fileLength) + kHeaderBytes;
    const uint32_t length = total > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(total);
    return {length, 2, command, transactionId};
}
int32_t StatusFromErrno(int error)
{
    switch (error) {
        case ECANCELED: return kCancelled;
        case ETIMEDOUT: return kTimeout;
        case EOPNOTSUPP:
        case ENOSYS: return kNotSupported;
        case EINVAL:
        case EOVERFLOW:
        case EFAULT: return kInvalidParam;
        case EBUSY:
        case EAGAIN: return kBusy;
        case EBADF: return kBadFd;
        case ENOMEM: return kNoMemory;
        case EPERM:
        case EACCES: return kNoPermission;
        case ENODEV:
        case ENOENT:
        case ESHUTDOWN: return kNoDevice;
        default: return kIoError;
    }
}
Result Result::Error(int error)
{
    Result result;
    result.status = StatusFromErrno(error);
    result.systemError = error;
    return result;
}
CancelAbility Capabilities::For(Operation operation) const
{
    switch (operation) {
        case Operation::Read: return read;
        case Operation::Write: return write;
        case Operation::FileIoctl: return fileIoctl;
        case Operation::EventIoctl: return eventIoctl;
        case Operation::None: return CancelAbility::Unsupported;
    }
    return CancelAbility::Unsupported;
}

SysResult PosixSyscalls::Open(const std::string &path)
{
    return Captured(::open(path.c_str(), O_RDWR | O_CLOEXEC));
}
SysResult PosixSyscalls::Dup(int fd)
{
    return Captured(::fcntl(fd, F_DUPFD_CLOEXEC, 0));
}
SysResult PosixSyscalls::Close(int fd)
{
    // Retrying close(EINTR) can close an unrelated, reused descriptor on Linux.
    return Captured(::close(fd));
}
SysResult PosixSyscalls::Read(int fd, void *data, std::size_t size)
{
    return Captured(::read(fd, data, size));
}
SysResult PosixSyscalls::Write(int fd, const void *data, std::size_t size)
{
    return Captured(::write(fd, data, size));
}
SysResult PosixSyscalls::Pwrite(int fd, const void *data, std::size_t size, int64_t offset)
{
    static_assert(sizeof(off_t) == 8);
    return Captured(::pwrite(fd, data, size, static_cast<off_t>(offset)));
}
SysResult PosixSyscalls::Ioctl(int fd, unsigned long request, void *argument)
{
    return Captured(::ioctl(fd, request, argument));
}
Capabilities PosixSyscalls::Cancellation() const
{
    // f_mtp has neither .poll nor .flush, and no local CANCEL ioctl. read's
    // interruptible wait is NOT proof of real-device signal cancellation;
    // file ioctl waits in noninterruptible flush_workqueue. No guarantees.
    return {};
}
SysResult PosixSyscalls::RequestCancel(Operation, std::thread::native_handle_type)
{
    return SysResult::Error(EOPNOTSUPP);
}

class CharCore::OwnedFd {
public:
    OwnedFd(std::shared_ptr<Syscalls> syscalls, int fd) : syscalls_(std::move(syscalls)), fd_(fd) {}
    ~OwnedFd()
    {
        if (fd_ >= 0) {
            (void)syscalls_->Close(fd_);
        }
    }
    int Get() const { return fd_; }
private:
    std::shared_ptr<Syscalls> syscalls_;
    int fd_;
};
struct CharCore::Job {
    Operation operation;
    std::function<Result(int)> action;
    std::shared_ptr<OwnedFd> file;
    std::promise<Result> completion;
};

CharCore::CharCore(std::shared_ptr<Syscalls> syscalls, std::string devicePath, Limits limits)
    : syscalls_(std::move(syscalls)), devicePath_(std::move(devicePath)), limits_(limits)
{
    if (!syscalls_ || devicePath_.empty() || limits_.maxBufferedContainer < kHeaderBytes ||
        limits_.maxBufferedContainer > UINT32_MAX || limits_.maxQueuedJobs == 0) {
        throw std::invalid_argument("invalid char backend or limits");
    }
}
CharCore::~CharCore()
{
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopRequested_ = true;
        if (worker_.joinable()) {
            state_ = State::Stopping;
        }
        CancelQueuedLocked();
        workCv_.notify_all();
    }
    // Never detach or close an FD behind an in-flight syscall. A retained
    // STOPPING service is usable for diagnostics; destroying it may block.
    if (worker_.joinable()) {
        worker_.join();
    }
    joined_ = true;
    (void)ReleaseAfterJoin();
}
Result CharCore::Start()
{
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == State::Stopping) {
        return Status(kBusy);
    }
    if (state_ == State::Running) {
        return {};
    }
    const SysResult opened = syscalls_->Open(devicePath_);
    if (opened.value < 0) {
        return Result::Error(opened.error);
    }
    if (opened.value > std::numeric_limits<int>::max()) {
        return Status(kBadFd);
    }
    fd_ = static_cast<int>(opened.value);
    state_ = State::Running;
    stopRequested_ = false;
    exited_ = false;
    joined_ = false;
    cancellationStatus_ = kSuccess;
    try {
        worker_ = std::thread(&CharCore::Worker, this);
    } catch (const std::system_error &) {
        (void)syscalls_->Close(fd_);
        fd_ = -1;
        state_ = State::Stopped;
        exited_ = true;
        joined_ = true;
        return Status(kThreadCreate);
    }
    return {};
}
void CharCore::CancelQueuedLocked()
{
    while (!jobs_.empty()) {
        auto job = std::move(jobs_.front());
        jobs_.pop_front();
        job->action = {};
        job->file.reset();
        job->completion.set_value(Result::Error(ECANCELED));
    }
}
StopReport CharCore::Stop(std::chrono::milliseconds deadline)
{
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    std::unique_lock<std::mutex> lock(mutex_);
    StopReport report;
    if (deadline.count() < 0 || deadline > std::chrono::hours(24)) {
        report.result = Status(kInvalidParam);
        report.joined = joined_;
        report.busyResources = fd_ >= 0 || worker_.joinable();
        return report;
    }
    if (state_ == State::Stopped) {
        report.joined = joined_;
        return report;
    }
    state_ = State::Stopping;
    stopRequested_ = true;
    CancelQueuedLocked();
    workCv_.notify_all();
    if (active_ != Operation::None) {
        if (syscalls_->Cancellation().For(active_) == CancelAbility::Unsupported) {
            cancellationStatus_ = kNotSupported;
        } else {
            const auto cancelled = syscalls_->RequestCancel(active_, worker_.native_handle());
            cancellationStatus_ = cancelled.value < 0 ? StatusFromErrno(cancelled.error) : kSuccess;
        }
    }
    report.cancellationStatus = cancellationStatus_;
    const auto until = std::chrono::steady_clock::now() + deadline;
    if (!exitCv_.wait_until(lock, until, [this] { return exited_; })) {
        report.result = Result::Error(ETIMEDOUT);
        report.busyResources = true;
        report.deadlineExpired = true;
        return report;
    }
    lock.unlock();
    try {
        // A notification is not a join. Resources are released only AFTER
        // join succeeds. The deadline bounds waiting, not OS scheduling.
        if (worker_.joinable()) {
            worker_.join();
        }
    } catch (const std::system_error &) {
        report.result = Status(kIoError);
        report.busyResources = true;
        return report;
    }
    {
        std::lock_guard<std::mutex> joinedLock(mutex_);
        joined_ = true;
    }
    report.joined = true;
    report.result = ReleaseAfterJoin();
    return report;
}
Result CharCore::ReleaseAfterJoin()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!joined_ || worker_.joinable()) {
        return Status(kBusy);
    }
    Result result;
    if (fd_ >= 0) {
        const auto closed = syscalls_->Close(fd_);
        fd_ = -1;
        if (closed.value < 0) {
            result = Result::Error(closed.error);
        }
    }
    ClearWrite();
    std::vector<uint8_t>().swap(writeBuffer_);
    writePoisoned_ = false;
    state_ = State::Stopped;
    active_ = Operation::None;
    activeFileFd_ = -1;
    return result;
}
Snapshot CharCore::Inspect() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    Snapshot snapshot;
    snapshot.state = state_;
    snapshot.active = active_;
    snapshot.charFd = fd_;
    snapshot.activeFileFd = activeFileFd_;
    snapshot.joined = joined_;
    snapshot.busyResources = fd_ >= 0 || activeFileFd_ >= 0 || !joined_;
    snapshot.queuedJobs = jobs_.size();
    snapshot.pendingWriteBytes = pendingWriteBytes_.load();
    snapshot.writePoisoned = writePoisoned_.load();
    return snapshot;
}
Capabilities CharCore::Cancellation() const
{
    return syscalls_->Cancellation();
}
Result CharCore::Submit(Operation operation, std::function<Result(int)> action,
    std::shared_ptr<OwnedFd> file)
{
    try {
        auto job = std::make_shared<Job>();
        job->operation = operation;
        job->action = std::move(action);
        job->file = std::move(file);
        auto completion = job->completion.get_future();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ != State::Running) {
                return Status(state_ == State::Stopping ? kBusy : kNotStarted);
            }
            if (jobs_.size() >= limits_.maxQueuedJobs) {
                return Status(kQueueFull);
            }
            jobs_.push_back(job);
        }
        // The queue/worker is the sole owner, even while this caller waits.
        job.reset();
        workCv_.notify_one();
        return completion.get();
    } catch (const std::bad_alloc &) {
        return Status(kNoMemory);
    }
}
void CharCore::Worker()
{
    for (;;) {
        std::shared_ptr<Job> job;
        int charFd;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            workCv_.wait(lock, [this] { return stopRequested_ || !jobs_.empty(); });
            if (stopRequested_ && jobs_.empty()) {
                exited_ = true;
                exitCv_.notify_all();
                return;
            }
            job = std::move(jobs_.front());
            jobs_.pop_front();
            active_ = job->operation;
            activeFileFd_ = job->file ? job->file->Get() : -1;
            charFd = fd_;
        }
        Result result;
        try {
            result = job->action(charFd);
        } catch (const std::bad_alloc &) {
            result = Status(kNoMemory);
        } catch (const std::exception &) {
            result = Status(kIoError);
        }
        job->action = {};
        job->file.reset();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_ = Operation::None;
            activeFileFd_ = -1;
        }
        // Close service-owned file copies BEFORE publishing completion.
        job->completion.set_value(result);
    }
}
Result CharCore::Read(std::vector<uint8_t> &data)
{
    data.clear();
    try {
        auto buffer = std::make_shared<std::vector<uint8_t>>(kReadBytes);
        const Result result = Submit(Operation::Read, [this, buffer](int fd) {
            SysResult read;
            for (;;) {
                read = syscalls_->Read(fd, buffer->data(), buffer->size());
                if (read.value >= 0 || read.error != EINTR) {
                    break;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopRequested_) {
                    return Result::Error(ECANCELED);
                }
            }
            if (read.value < 0) {
                return Result::Error(read.error);
            }
            if (read.value == 0 || static_cast<std::size_t>(read.value) > kReadBytes) {
                return Status(kIoError);
            }
            const std::size_t bytes = static_cast<std::size_t>(read.value);
            buffer->resize(bytes);
            Result out;
            out.bytes = bytes;
            out.wireBytes = bytes;
            return out;
        });
        if (result.status == kSuccess) {
            data.swap(*buffer);
        }
        return result;
    } catch (const std::bad_alloc &) {
        return Status(kNoMemory);
    }
}
void CharCore::ClearWrite()
{
    writeBuffer_.clear();
    pendingWriteBytes_ = 0;
}
Result CharCore::ProcessWrite(int fd, const std::vector<uint8_t> &data)
{
    if (writePoisoned_) {
        return Status(kIoError);
    }
    if (data.empty()) {
        return {};
    }
    if (data.size() > limits_.maxBufferedContainer ||
        writeBuffer_.size() > limits_.maxBufferedContainer - data.size()) {
        ClearWrite();
        return Status(kInvalidParam);
    }
    writeBuffer_.insert(writeBuffer_.end(), data.begin(), data.end());
    pendingWriteBytes_ = writeBuffer_.size();
    Result out;
    out.bytes = data.size();
    out.staged = true;
    if (writeBuffer_.size() < 4) {
        return out;
    }
    const uint32_t length = Le32(writeBuffer_.data());
    if (length < kHeaderBytes || length > limits_.maxBufferedContainer || writeBuffer_.size() > length) {
        ClearWrite();
        return Status(kInvalidParam);
    }
    if (writeBuffer_.size() < kHeaderBytes) {
        return out;
    }
    Header header;
    (void)DecodeHeader(writeBuffer_.data(), writeBuffer_.size(), header);
    if (header.type < 1 || header.type > 4) {
        ClearWrite();
        return Status(kInvalidParam);
    }
    if (writeBuffer_.size() < length) {
        return out;
    }
    // mtp_write emits a ZLP per syscall for a maxpacket-aligned count.
    // NEVER write fragments or retry a short syscall as another transfer.
    const auto written = syscalls_->Write(fd, writeBuffer_.data(), writeBuffer_.size());
    const std::size_t expected = writeBuffer_.size();
    ClearWrite();
    if (written.value < 0) {
        writePoisoned_ = true;
        return Result::Error(written.error);
    }
    if (static_cast<std::size_t>(written.value) != expected) {
        writePoisoned_ = true;
        return Status(kIoError);
    }
    out.staged = false;
    out.wireBytes = expected;
    return out;
}
Result CharCore::Write(const std::vector<uint8_t> &data)
{
    try {
        return Submit(Operation::Write, [this, bytes = data](int fd) { return ProcessWrite(fd, bytes); });
    } catch (const std::bad_alloc &) {
        return Status(kNoMemory);
    }
}
Result CharCore::SendFile(const FileSlice &slice, FdDelivery delivery)
{
    return TransferFile(slice, delivery, false, {});
}
Result CharCore::ReceiveFile(const FileSlice &slice, FdDelivery delivery)
{
    return TransferFile(slice, delivery, true, {});
}
Result CharCore::ReceiveFileWithInitialPayload(const FileSlice &slice, FdDelivery delivery,
    const std::vector<uint8_t> &payload)
{
    return TransferFile(slice, delivery, true, payload);
}
Result CharCore::TransferFile(const FileSlice &slice, FdDelivery delivery, bool receive,
    const std::vector<uint8_t> &prefix)
{
    if (delivery == FdDelivery::Unbound) {
        return Status(kNotSupported);
    }
    std::shared_ptr<OwnedFd> owned;
    bool transferredOwnershipEstablished = false;
    try {
        // Transferred FDs must close even if validation/Start/queue checks fail.
        if (delivery == FdDelivery::TransferredService && slice.fd >= 0) {
            owned = std::make_shared<OwnedFd>(syscalls_, slice.fd);
            transferredOwnershipEstablished = true;
        }
        if (slice.fd < 0) {
            return Status(kBadFd);
        }
        if (slice.offset < 0 || slice.length < 0 ||
            slice.offset > std::numeric_limits<int64_t>::max() - slice.length ||
            prefix.size() > static_cast<uint64_t>(slice.length)) {
            return Status(kInvalidParam);
        }
        const bool withHeader = !receive && (slice.command != 0 || slice.transactionId != 0);
        if (withHeader && slice.length > std::numeric_limits<int64_t>::max() -
            static_cast<int64_t>(kHeaderBytes)) {
            return Status(kInvalidParam);
        }
        if (delivery == FdDelivery::BorrowedCaller) {
            const auto duplicate = syscalls_->Dup(slice.fd);
            if (duplicate.value < 0) {
                return Result::Error(duplicate.error);
            }
            if (duplicate.value > std::numeric_limits<int>::max()) {
                return Status(kBadFd);
            }
            const int duplicatedFd = static_cast<int>(duplicate.value);
            try {
                owned = std::make_shared<OwnedFd>(syscalls_, duplicatedFd);
            } catch (...) {
                (void)syscalls_->Close(duplicatedFd);
                throw;
            }
        }
        const int fileFd = owned->Get();
        std::function<Result(int)> action =
            [this, slice, receive, withHeader, fileFd, initial = prefix](int charFd) {
                std::size_t consumed = 0;
                while (consumed < initial.size()) {
                    const auto written = syscalls_->Pwrite(fileFd, initial.data() + consumed,
                        initial.size() - consumed, slice.offset + static_cast<int64_t>(consumed));
                    if (written.value < 0) {
                        return Result::Error(written.error);
                    }
                    if (written.value == 0 || static_cast<std::size_t>(written.value) > initial.size() - consumed) {
                        return Status(kIoError);
                    }
                    consumed += static_cast<std::size_t>(written.value);
                }
                FileRange range;
                range.fd = fileFd;
                range.offset = slice.offset + static_cast<int64_t>(consumed);
                range.length = receive && slice.length == static_cast<int64_t>(UINT32_MAX) ?
                    slice.length : slice.length - static_cast<int64_t>(consumed);
                range.command = slice.command;
                range.transactionId = slice.transactionId;
                if (range.length == 0 && !withHeader) {
                    return Result{};
                }
                const unsigned long request = receive ? kReceiveFile : (withHeader ? kSendFileWithHeader : kSendFile);
                const auto transferred = syscalls_->Ioctl(charFd, request, &range);
                // flush_workqueue may remain live on signals. Do NOT retry an
                // ioctl, reinterpret positive byte counts, or close to cancel.
                if (transferred.value < 0) {
                    return Result::Error(transferred.error);
                }
                return transferred.value == 0 ? Result{} : Status(kIoError);
            };
        transferredOwnershipEstablished = true;
        return Submit(Operation::FileIoctl, std::move(action), std::move(owned));
    } catch (const std::bad_alloc &) {
        if (delivery == FdDelivery::TransferredService && !transferredOwnershipEstablished && slice.fd >= 0) {
            (void)syscalls_->Close(slice.fd);
        }
        return Status(kNoMemory);
    }
}
Result CharCore::SendEvent(const std::vector<uint8_t> &event)
{
    if (event.empty() || event.size() > kMaxEventBytes) {
        return Status(kInvalidParam);
    }
    try {
        return Submit(Operation::EventIoctl, [this, bytes = event](int fd) mutable {
            EventRange range{bytes.size(), bytes.data()};
            const auto sent = syscalls_->Ioctl(fd, kSendEvent, &range);
            if (sent.value < 0) {
                return Result::Error(sent.error);
            }
            return sent.value == 0 ? Result{} : Status(kIoError);
        });
    } catch (const std::bad_alloc &) {
        return Status(kNoMemory);
    }
}

} // namespace mtpchar
