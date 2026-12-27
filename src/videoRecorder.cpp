#include "videoRecorder.h"
#include "recordingFile.h"
#include "runtimeStats.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <system_error>

// Include backing buffers, side data and stream metadata in the byte budget.
static uint64_t retainedBytes(const EncodedFrame &frame)
{
    const auto *packet = frame.packet.get();
    uint64_t size = packet->size;
    if (packet->buf)
        size = std::max<uint64_t>(size, packet->buf->size);
    for (int i = 0; i < packet->side_data_elems; ++i)
        size += packet->side_data[i].size;
    if (frame.params)
        size += frame.params->extradata_size;
    return size;
}

void VideoRecorder::start()
{
    writer = std::thread(&VideoRecorder::run, this);
}

static RecordState storageFailure(StorageError error)
{
    switch (error)
    {
    case StorageError::Full: return RecordState::StorageFull;
    case StorageError::ReadOnly: return RecordState::StorageReadOnly;
    case StorageError::Changed: return RecordState::StorageChanged;
    default: return RecordState::Error;
    }
}

static bool failed(RecordState state)
{
    return state == RecordState::Error || state == RecordState::BufferFull ||
           state == RecordState::StorageFull || state == RecordState::StorageReadOnly ||
           state == RecordState::StorageChanged;
}

void VideoRecorder::watchStorage(const char *directory)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (quitting)
        return;
    watchedDirectory = directory ? directory : "";
    space = {};
    if (!watchedDirectory.empty() && !monitor.joinable())
    {
        try
        {
            monitor = std::thread(&VideoRecorder::monitorStorage, this);
        }
        catch (const std::system_error &)
        {
            // Space display is optional. Writers still enforce the reserve.
            watchedDirectory.clear();
        }
    }
    refresh.notify_one();
}

void VideoRecorder::monitorStorage()
{
    std::unique_lock<std::mutex> lock(mutex);
    while (!quitting)
    {
        // An idle probe on a slow card must never occupy the writer or the UI.
        // While recording, use the writer's own per-second checks instead.
        if (watchedDirectory.empty() || accepting() || state == RecordState::Stopping)
        {
            refresh.wait(lock);
            continue;
        }
        const auto path = watchedDirectory;
        lock.unlock();
        const auto sample = storageInfo(path.c_str());
        lock.lock();
        if (path == watchedDirectory && !accepting() && state != RecordState::Stopping && !quitting)
        {
            space = sample;
            refresh.wait_for(lock, std::chrono::seconds(5));
        }
    }
}

bool VideoRecorder::accepting() const
{
    return state == RecordState::Starting || state == RecordState::Recording;
}

bool VideoRecorder::requestStart(const CaptureTarget &base)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (quitting || !base || accepting() || state == RecordState::Stopping)
        return false;
    target = base;
    first = true;
    state = RecordState::Starting;
    return true;
}

void VideoRecorder::updateRate(unsigned size, uint64_t receivedMs)
{
    // Count the compressed bytes actually arriving, including during preview.
    // Exclude discontinuities and suppress estimates until one complete second.
    if (!size || !lastPacketMs || receivedMs - lastPacketMs >= 1000)
    {
        rateStart = lastPacketMs = receivedMs;
        bytesPerSecond = windowBytes = 0;
        return;
    }
    lastPacketMs = receivedMs;
    windowBytes += size;
    const auto elapsed = receivedMs - rateStart;
    if (elapsed >= 1000)
    {
        bytesPerSecond = windowBytes * 1000 / elapsed;
        windowBytes = 0;
        rateStart = receivedMs;
    }
}

void VideoRecorder::submit(const VideoCodec &codec, uint64_t receivedMs)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (!receivedMs)
        receivedMs = monotonicMs();
    updateRate(codec.packetBytes(), receivedMs);
    if (!accepting())
        return;
    if (outstanding >= MaxFrames)
        return drain(RecordState::BufferFull);

    auto frame = codec.referenceFrame(first);
    if (!frame.packet)
        return drain(RecordState::Error);
    // Give the writer a private compressed payload. Neither a decoder buffer
    // nor a demuxer's larger backing allocation crosses the thread boundary.
    if (static_cast<size_t>(frame.packet->size) > MaxBytes - bytes)
        return drain(RecordState::BufferFull);
    if (av_packet_make_writable(frame.packet.get()) < 0)
        return drain(RecordState::Error);
    const auto size = retainedBytes(frame);
    if (size > MaxBytes - bytes)
        return drain(RecordState::BufferFull);
    first = false;
    ++outstanding;
    bytes += size;
    queue.push_back({std::move(frame), receivedMs});
    wake.notify_one();
}

// Stop accepting packets immediately. The writer drains admitted packets
// before publishing a terminal status or accepting a different path.
void VideoRecorder::drain(RecordState result)
{
    finishAs = result;
    state = RecordState::Stopping;
    wake.notify_one();
}

void VideoRecorder::requestStop(bool disconnected)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (disconnected)
        rateStart = lastPacketMs = windowBytes = bytesPerSecond = 0;
    if (!accepting())
        return;
    // A manual cancellation before the first packet is intentional. Losing
    // the stream at that point leaves no file and must fail an unseen shutdown.
    if (first)
        drain(disconnected ? RecordState::Error : RecordState::Idle);
    else
        drain(disconnected ? RecordState::Interrupted : RecordState::Saved);
}

RecordState VideoRecorder::poll(RecordState *stoppingError, StorageInfo *storage)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (storage)
    {
        *storage = space;
        const auto now = monotonicMs();
        if (space.checkedMs && space.error == StorageError::None && space.availableBytes > StorageReserveBytes &&
            bytesPerSecond && now - lastPacketMs < 1000 && now - space.checkedMs < 10000)
        {
            storage->remainingSeconds = (space.availableBytes - StorageReserveBytes) / bytesPerSecond;
            storage->estimateValid = true;
        }
    }
    if (stoppingError)
    {
        const bool abnormal = failed(finishAs) || finishAs == RecordState::Interrupted;
        *stoppingError = state == RecordState::Stopping && abnormal ? finishAs : RecordState::Idle;
    }
    // An early warning cannot acknowledge a later failure during finalization.
    if (failed(state))
        unreportedError = false;
    return state;
}

bool VideoRecorder::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        quitting = true;
        if (accepting())
            drain(first ? RecordState::Error : RecordState::Saved);
        wake.notify_one();
        refresh.notify_one();
    }
    if (writer.joinable())
        writer.join();
    if (monitor.joinable())
        monitor.join();
    return !unreportedError;
}

void VideoRecorder::run()
{
    RecordingFile file;
    unsigned written = 0;
    std::unique_lock<std::mutex> lock(mutex);
    for (;;)
    {
        wake.wait(lock, [this] { return quitting || !queue.empty() || state == RecordState::Stopping; });
        if (!queue.empty())
        {
            auto packet = std::move(queue.front());
            queue.pop_front();
            const size_t size = retainedBytes(packet.frame);
            const bool opening = packet.frame.params != nullptr;
            // target is immutable until this recording reaches a terminal state.
            lock.unlock();
            const bool ok = opening ? file.open(target, std::move(packet.frame)) : file.write(packet.frame);
            if (opening && ok)
                traceEvent("Recording first packet and cover written");
            packet.frame = {};
            lock.lock();
            if (file.storage().checkedMs)
                space = file.storage();
            --outstanding;
            bytes -= size;
            if (!ok)
            {
                queue.clear();
                bytes = outstanding = 0;
                drain(storageFailure(file.error()));
            }
            else
            {
                ++written;
                if (state == RecordState::Starting)
                    state = RecordState::Recording;
            }
        }
        else if (state == RecordState::Stopping)
        {
            lock.unlock();
            const bool saved = file.finish();
            target = {};
            lock.lock();
            state = saved ? finishAs : storageFailure(file.error());
            refresh.notify_one();
            if (failed(state))
                unreportedError = true;
            const auto result = state;
            lock.unlock();
            traceEvent("Recording closed");
            fprintf(stderr, "Recorder: %u frames, %s\n", written,
                    result == RecordState::Saved ? "saved" :
                    result == RecordState::Interrupted ? "video lost" :
                    result == RecordState::BufferFull ? "queue full" :
                    result == RecordState::StorageFull ? "storage full" :
                    result == RecordState::StorageReadOnly ? "storage read only" :
                    result == RecordState::StorageChanged ? "storage changed" :
                    result == RecordState::Idle ? "canceled" : "write error");
            written = 0;
            lock.lock();
        }
        else if (quitting)
            return;
    }
}
