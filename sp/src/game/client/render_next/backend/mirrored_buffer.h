#pragma once

#include "gpu_buffer.hpp"
#include "gpu_command_buffer.hpp"
#include "gpu_device.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

// The CPU copy is kept in chunks when chunk_bytes is set: a growing buffer then never needs
// one block for all of its data, which a 32-bit process often cannot find after a few levels.
// Data() requires a single chunk; At() points into the chunk that holds one appended range.
template<typename T>
class MirroredBuffer
{
public:
    struct Slice
    {
        uint32_t offset = 0;
        uint32_t count = 0;
    };

    explicit MirroredBuffer(gpu::BufferFlags flags = gpu::BufferFlags::kNone, uint32_t growth_elements = 1,
        uint64_t chunk_bytes = 0)
        : flags_(flags), growth_bytes_(uint64_t(growth_elements) * sizeof(T)),
          chunk_elements_(chunk_bytes ? (std::max)(size_t(chunk_bytes / sizeof(T)), size_t(1)) : SIZE_MAX)
    {
        assert(growth_elements > 0);
    }

    MirroredBuffer(MirroredBuffer const&) = delete;
    MirroredBuffer& operator=(MirroredBuffer const&) = delete;
    MirroredBuffer(MirroredBuffer&&) = default;
    MirroredBuffer& operator=(MirroredBuffer&&) = default;

    Slice Append(std::vector<T> const& data)
    {
        return Append(data.begin(), data.end());
    }

    template<typename TIterator>
    Slice Append(TIterator first, TIterator last)
    {
        Slice slice = {size_, static_cast<uint32_t>(std::distance(first, last))};
        if (slice.count == 0)
        {
            return slice;
        }

        std::vector<T>& chunk = ChunkFor(slice.count);
        chunk.insert(chunk.end(), first, last);
        size_ += slice.count;
        MarkDirty(slice.offset, slice.count);
        return slice;
    }

    Slice Append(T const& value)
    {
        Slice slice = {size_, 1};
        ChunkFor(1).push_back(value);
        ++size_;
        MarkDirty(slice.offset, slice.count);
        return slice;
    }

    // Keep the resident prefix. The next Append overwrites only the transient suffix.
    void Truncate(uint32_t retained)
    {
        assert(retained <= Size());
        while (!chunks_.empty() && chunks_.back().start >= retained && chunks_.size() > 1)
            chunks_.pop_back();
        if (!chunks_.empty())
            chunks_.back().data.resize(retained - chunks_.back().start);
        size_ = retained;
        if (dirty_)
            dirty_count_ = dirty_offset_ < retained ? (std::min)(dirty_count_, retained - dirty_offset_) : 0;
    }

    void Clear()
    {
        ClearChunks();
        ClearDirty();
        dirty_ = true;
    }

    void Reset()
    {
        ClearChunks();
        std::vector<Chunk>().swap(chunks_);
        gpu_buffer_.reset();
        staging_buffer_.reset();
        ClearDirty();
    }

    void Sync(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer)
    {
        uint32_t element_count = size_ == 0 ? 1u : size_;
        uint64_t required_size = static_cast<uint64_t>(sizeof(T)) * element_count;

        if (!gpu_buffer_ || gpu_buffer_->GetSize() < required_size)
        {
            if (!gpu_buffer_)
                gpu_buffer_ = device->CreateBuffer(Capacity(required_size), sizeof(T), flags_);
            else
                gpu_buffer_->Resize(Capacity(required_size));
            ClearDirty();
            if (size_ == 0)
                UploadZero(device, cmd_buffer);
            else
                UploadRuns(device, cmd_buffer, {{0u, size_}});
            return;
        }

        if (!dirty_ && pages_.empty())
        {
            return;
        }

        if (size_ == 0)
        {
            UploadZero(device, cmd_buffer);
        }
        else
        {
            UploadRuns(device, cmd_buffer, CollectRuns());
        }
        ClearDirty();
    }

    bool Empty() const
    {
        return size_ == 0;
    }

    uint32_t Size() const
    {
        return size_;
    }

    T const& operator[](size_t index) const
    {
        Chunk const& chunk = FindChunk(uint32_t(index));
        return chunk.data[index - chunk.start];
    }

    T* Data()
    {
        assert(chunks_.size() <= 1);
        return chunks_.empty() ? nullptr : chunks_[0].data.data();
    }

    T const* Data() const
    {
        assert(chunks_.size() <= 1);
        return chunks_.empty() ? nullptr : chunks_[0].data.data();
    }

    // The element at offset. The range one Append added is contiguous from its first element.
    T* At(uint32_t offset)
    {
        Chunk& chunk = const_cast<Chunk&>(FindChunk(offset));
        return chunk.data.data() + (offset - chunk.start);
    }

    T const* At(uint32_t offset) const
    {
        Chunk const& chunk = FindChunk(offset);
        return chunk.data.data() + (offset - chunk.start);
    }

    // Sparse changes to resident items must not expand the upload of the dynamic tail.
    void MarkPatch(uint32_t index)
    {
        assert(index < Size());
        uint32_t const page = index / kPageSize;
        if (pages_.size() <= page)
            pages_.resize(page + 1);
        pages_[page] = true;
    }

    void MarkDirtyRange(uint32_t offset, uint32_t count)
    {
        MarkDirty(offset, count);
    }

    gpu::BufferPtr const& GpuBuffer() const
    {
        return gpu_buffer_;
    }

private:
    struct Chunk
    {
        uint32_t start = 0;
        std::vector<T> data;
    };

    // The chunk that takes count more elements. A chunk is never grown past chunk_elements_
    // unless one Append is larger, so its own reallocation stays small.
    std::vector<T>& ChunkFor(size_t count)
    {
        if (chunks_.empty())
            chunks_.push_back({size_, {}});
        std::vector<T>* chunk = &chunks_.back().data;
        size_t const needed = chunk->size() + count;
        if (!chunk->empty() && needed > chunk_elements_)
        {
            chunk->shrink_to_fit();
            chunks_.push_back({size_, {}});
            chunk = &chunks_.back().data;
        }
        if (chunk->size() + count > chunk->capacity())
        {
            size_t const grown = (std::min)(chunk->capacity() * 2, chunk_elements_);
            chunk->reserve((std::max)(chunk->size() + count, grown));
        }
        return *chunk;
    }

    Chunk const& FindChunk(uint32_t offset) const
    {
        assert(offset < size_);
        if (chunks_.size() == 1)
            return chunks_[0];
        auto it = std::upper_bound(chunks_.begin(), chunks_.end(), offset,
            [](uint32_t value, Chunk const& chunk) { return value < chunk.start; });
        return *(it - 1);
    }

    void ClearChunks()
    {
        // Keep the first chunk's storage: per-frame buffers are cleared and refilled.
        if (chunks_.size() > 1)
            chunks_.resize(1);
        if (!chunks_.empty())
            chunks_[0].data.clear();
        size_ = 0;
    }

    // Resize stalls the device. Round streaming buffers up on both heaps.
    uint64_t Capacity(uint64_t bytes) const
    {
        return ((bytes + growth_bytes_ - 1) / growth_bytes_) * growth_bytes_;
    }

    std::vector<std::pair<uint32_t, uint32_t>> CollectRuns()
    {
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        uint32_t const limit = Size();
        for (uint32_t i = 0; i < pages_.size() && i * kPageSize < limit;)
        {
            uint32_t const first = i++;
            if (!pages_[first])
                continue;
            while (i < pages_.size() && pages_[i])
                ++i;
            uint32_t const begin = first * kPageSize;
            uint32_t const end = (std::min)(i * kPageSize, limit);
            if (!dirty_count_ || begin >= dirty_offset_ + dirty_count_ || end <= dirty_offset_)
                runs.push_back({begin, end});
            else
                MarkDirty(begin, end - begin);
        }
        if (dirty_count_)
            runs.push_back({dirty_offset_, (std::min)(dirty_offset_ + dirty_count_, limit)});
        return runs;
    }

    // Calls fn(first, count) for the parts of [begin, end) that lie in one chunk each.
    template<typename TFunction>
    void ForEachPiece(uint32_t begin, uint32_t end, TFunction&& fn) const
    {
        while (begin < end)
        {
            Chunk const& chunk = FindChunk(begin);
            uint32_t const chunk_end = chunk.start + static_cast<uint32_t>(chunk.data.size());
            uint32_t const piece_end = (std::min)(end, chunk_end);
            fn(chunk.data.data() + (begin - chunk.start), begin, piece_end - begin);
            begin = piece_end;
        }
    }

    void UploadRuns(gpu::DevicePtr const& device, gpu::CommandBuffer& commands,
        std::vector<std::pair<uint32_t, uint32_t>> const& runs)
    {
        // All copies are recorded before submission, so each needs its own staging range.
        uint64_t total = 0;
        for (auto const& run : runs)
            total += uint64_t(run.second - run.first) * sizeof(T);
        if (total == 0)
            return;

        // An upload buffer is mapped address space in a 32-bit process. Small updates reuse one
        // buffer. A large upload gets a buffer per piece, which the command buffer keeps alive
        // until the copy has executed.
        constexpr uint64_t kKeptStagingBytes = 16ull << 20;
        if (total > kKeptStagingBytes)
        {
            staging_buffer_.reset();
            for (auto const& run : runs)
            {
                ForEachPiece(run.first, run.second, [&](T const* src, uint32_t first, uint32_t count) {
                    uint64_t const size = uint64_t(count) * sizeof(T);
                    gpu::BufferPtr staging = device->CreateBuffer(size, sizeof(T), gpu::BufferFlags::kCpuAccess);
                    std::memcpy(staging->Map(), src, size_t(size));
                    staging->Unmap();
                    commands.CopyBuffer(staging, 0, gpu_buffer_, uint64_t(first) * sizeof(T), size);
                });
            }
            return;
        }

        EnsureStagingBuffer(device, total);
        auto* mapped = static_cast<uint8_t*>(staging_buffer_->Map());
        uint64_t cursor = 0;
        for (auto const& run : runs)
        {
            ForEachPiece(run.first, run.second, [&](T const* src, uint32_t first, uint32_t count) {
                uint64_t const size = uint64_t(count) * sizeof(T);
                std::memcpy(mapped + cursor, src, size_t(size));
                commands.CopyBuffer(staging_buffer_, cursor, gpu_buffer_, uint64_t(first) * sizeof(T), size);
                cursor += size;
            });
        }
        staging_buffer_->Unmap();
    }

    void UploadZero(gpu::DevicePtr const& device, gpu::CommandBuffer& cmd_buffer)
    {
        EnsureStagingBuffer(device, sizeof(T));
        std::memset(staging_buffer_->Map(), 0, sizeof(T));
        staging_buffer_->Unmap();
        cmd_buffer.CopyBuffer(staging_buffer_, 0, gpu_buffer_, 0, sizeof(T));
    }

    void EnsureStagingBuffer(gpu::DevicePtr const& device, uint64_t required_size)
    {
        if (!staging_buffer_)
        {
            staging_buffer_ = device->CreateBuffer(Capacity(required_size), sizeof(T), gpu::BufferFlags::kCpuAccess);
            return;
        }

        if (staging_buffer_->GetSize() < required_size)
        {
            staging_buffer_->Resize(Capacity(required_size));
        }
    }

    void MarkDirty(uint32_t offset, uint32_t count)
    {
        if (count == 0)
        {
            return;
        }

        if (!dirty_)
        {
            dirty_ = true;
            dirty_offset_ = offset;
            dirty_count_ = count;
            return;
        }

        uint32_t dirty_end = (std::max)(dirty_offset_ + dirty_count_, offset + count);
        dirty_offset_ = (std::min)(dirty_offset_, offset);
        dirty_count_ = dirty_end - dirty_offset_;
    }

    void ClearDirty()
    {
        pages_.clear();
        dirty_ = false;
        dirty_offset_ = 0;
        dirty_count_ = 0;
    }

private:
    gpu::BufferFlags flags_;
    uint64_t growth_bytes_;
    size_t chunk_elements_;
    std::vector<Chunk> chunks_;
    uint32_t size_ = 0;
    gpu::BufferPtr gpu_buffer_;
    gpu::BufferPtr staging_buffer_;
    static constexpr uint32_t kPageSize = 256;
    std::vector<uint8_t> pages_;
    bool dirty_ = false;
    uint32_t dirty_offset_ = 0;
    uint32_t dirty_count_ = 0;
};
