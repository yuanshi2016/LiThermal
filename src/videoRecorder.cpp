#include "videoRecorder.h"
#include "recordingFile.h"
#include "runtimeStats.h"
#include <algorithm>
#include <cstdio>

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

bool VideoRecorder::accepting() const
{
    return state == RecordState::Starting || state == RecordState::Recording;
}

bool VideoRecorder::requestStart(const char *base)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (quitting || !base || !*base || accepting() || state == RecordState::Stopping)
        return false;
    path = base;
    first = true;
    state = RecordState::Starting;
    return true;
}

void VideoRecorder::submit(const VideoCodec &codec)
{
    std::lock_guard<std::mutex> lock(mutex);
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
    queue.emplace_back(std::move(frame));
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
    if (!accepting())
        return;
    // A manual cancellation before the first packet is intentional. Losing
    // the stream at that point leaves no file and must fail an unseen shutdown.
    if (first)
        drain(disconnected ? RecordState::Error : RecordState::Idle);
    else
        drain(disconnected ? RecordState::Interrupted : RecordState::Saved);
}

RecordState VideoRecorder::poll(RecordState *stoppingError)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (stoppingError)
    {
        const bool abnormal = finishAs == RecordState::BufferFull || finishAs == RecordState::Error ||
                              finishAs == RecordState::Interrupted;
        *stoppingError = state == RecordState::Stopping && abnormal ? finishAs : RecordState::Idle;
    }
    // An early warning cannot acknowledge a later failure during finalization.
    if (state == RecordState::Error || state == RecordState::BufferFull)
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
    }
    if (writer.joinable())
        writer.join();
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
            auto frame = std::move(queue.front());
            queue.pop_front();
            const size_t size = retainedBytes(frame);
            const bool opening = frame.params != nullptr;
            // path is immutable until this recording reaches a terminal state.
            lock.unlock();
            const bool ok = opening ? file.open(path, std::move(frame)) : file.write(frame);
            if (opening && ok)
                traceEvent("Recording first packet and cover written");
            frame = {};
            lock.lock();
            --outstanding;
            bytes -= size;
            if (!ok)
            {
                queue.clear();
                bytes = outstanding = 0;
                drain(RecordState::Error);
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
            lock.lock();
            state = saved ? finishAs : RecordState::Error;
            if (state == RecordState::Error || state == RecordState::BufferFull)
                unreportedError = true;
            const auto result = state;
            lock.unlock();
            traceEvent("Recording closed");
            fprintf(stderr, "Recorder: %u frames, %s\n", written,
                    result == RecordState::Saved ? "saved" :
                    result == RecordState::Interrupted ? "video lost" :
                    result == RecordState::BufferFull ? "queue full" :
                    result == RecordState::Idle ? "canceled" : "write error");
            written = 0;
            lock.lock();
        }
        else if (quitting)
            return;
    }
}
