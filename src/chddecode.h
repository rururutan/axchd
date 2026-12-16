/** @file chddecode.h
 *  @brief Reusable CHD-contained filesystem enumerator and extractor.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace axchd {

/** A regular file found in the filesystem stored by a CHD image. */
struct ArchiveEntry {
    std::wstring path;       /**< Directory, with a trailing backslash when non-empty. */
    std::wstring filename;   /**< Leaf filename. */
    std::uint64_t size = 0;  /**< Uncompressed file size. */
    std::uint32_t location = 0; /**< Filesystem-specific first sector or cluster. */
    int opticalTrack = -1;    /**< Index of the optical track, or -1 for a legacy filesystem entry. */
    bool wholeTrack = false;  /**< Export the track payload instead of an ISO9660 file. */
    std::uint64_t timestamp = 0; /**< Unix timestamp in seconds, or zero when unavailable. */
};

/** Abstract random-access source used to open a CHD. */
class Input {
public:
    virtual ~Input() = default;
    virtual std::uint64_t size() const = 0;
    virtual bool read(std::uint64_t offset, void* data, std::size_t size) = 0;
};

/** Creates a random-access source for a disk file. */
std::shared_ptr<Input> openFileInput(const std::wstring& path, std::uint64_t offset = 0);

/** Creates a non-owning random-access source for a memory image. */
std::shared_ptr<Input> openMemoryInput(const void* data, std::size_t size);

/** Opens a CHD and exposes regular files from its ISO9660 or FAT filesystem. */
class Archive {
public:
    explicit Archive(std::shared_ptr<Input> input);
    ~Archive();
    Archive(Archive&&) noexcept;
    Archive& operator=(Archive&&) noexcept;
    Archive(const Archive&) = delete;
    Archive& operator=(const Archive&) = delete;

    /** Returns all regular files in filesystem traversal order. */
    const std::vector<ArchiveEntry>& entries() const;

    /** Extracts one entry to memory. */
    std::vector<std::uint8_t> extract(std::size_t index);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/** Quickly checks the CHD magic without parsing the filesystem. */
bool hasChdSignature(const void* data, std::size_t size);

} // namespace axchd
