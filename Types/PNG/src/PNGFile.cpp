#include "png.hpp"

#include <array>
#include <zlib.h>

using namespace GView::Type::PNG;

namespace
{
// CRC-32 (ISO 3309 / ITU-T V.42, reflected polynomial 0xEDB88320), computed over the type and the data of a chunk
constexpr std::array<uint32, 256> CRC_TABLE = []() {
    std::array<uint32, 256> table{};
    for (uint32 n = 0; n < 256; n++) {
        uint32 c = n;
        for (uint32 k = 0; k < 8; k++) {
            c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        table[n] = c;
    }
    return table;
}();

inline uint32 UpdateCrc(uint32 crc, const uint8* data, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        crc = CRC_TABLE[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

inline bool IsChunkTypeLetter(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

// how much of a text chunk is read from the file: enough compressed data for MAX_TEXT_SIZE inflated bytes
constexpr uint32 MAX_TEXT_CHUNK_READ = MAX_TEXT_SIZE * 16;

// inflates a zlib stream, keeping at most MAX_TEXT_SIZE bytes (a small zTXt can inflate to gigabytes)
bool InflateText(const uint8* input, size_t inputSize, std::string& output, bool& truncated)
{
    output.clear();
    truncated = false;
    if (inputSize == 0) {
        return false;
    }

    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) {
        return false;
    }

    output.resize(MAX_TEXT_SIZE);
    stream.next_in   = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input));
    stream.avail_in  = static_cast<uInt>(inputSize);
    stream.next_out  = reinterpret_cast<Bytef*>(output.data());
    stream.avail_out = static_cast<uInt>(output.size());

    const int ret         = inflate(&stream, Z_FINISH);
    const bool outputFull = stream.avail_out == 0;
    output.resize(stream.total_out);
    inflateEnd(&stream);

    if (ret == Z_STREAM_END) {
        return true;
    }
    if ((ret == Z_OK || ret == Z_BUF_ERROR) && outputFull) {
        truncated = true;
        return true;
    }
    return false;
}

size_t ReadNullTerminated(const uint8* data, size_t size, size_t pos, std::string& value)
{
    size_t end = pos;
    while (end < size && data[end] != 0) {
        end++;
    }
    value.assign(reinterpret_cast<const char*>(data) + pos, end - pos);
    return end < size ? end + 1 : size;
}

// number of bytes of the inflated IDAT stream for a (sub)image: every row starts with a filter type byte
uint64 FilteredImageSize(uint64 width, uint64 height, uint64 bitsPerPixel)
{
    if (width == 0 || height == 0) {
        return 0;
    }
    return height * (1 + (width * bitsPerPixel + 7) / 8);
}
} // namespace

void PNGFile::Reset()
{
    chunks.clear();
    texts.clear();
    issues.clear();

    ihdr            = {};
    hasIHDR         = false;
    hasIEND         = false;
    paletteEntries  = 0;
    hasTransparency = false;
    gamma.reset();
    srgbIntent.reset();
    physicalSize.reset();
    lastModified.reset();
    iccProfileName.reset();
    animation.reset();
    frameControlCount = 0;
    exifSize          = 0;
    idatCount         = 0;
    idatTotalSize     = 0;
    imageEndOffset    = 0;
    trailingDataSize  = 0;
    isAppleCgBI       = false;
}

void PNGFile::AddIssue(IssueType type, std::string_view text)
{
    issues.push_back({ type, std::string(text) });
}

uint32 PNGFile::ComputeChunkCrc(const Chunk& chunk)
{
    auto& data       = obj->GetData();
    uint32 crc       = 0xFFFFFFFF;
    uint64 pos       = chunk.offset + CHUNK_LENGTH_SIZE; // the CRC starts with the type
    uint64 remaining = static_cast<uint64>(chunk.length) + CHUNK_TYPE_SIZE;

    // the data of a chunk can be bigger than the cache: process it in blocks
    while (remaining > 0) {
        auto view = data.Get(pos, static_cast<uint32>(std::min<uint64>(remaining, 0x100000)), false);
        if (view.Empty()) {
            break;
        }
        crc = UpdateCrc(crc, view.GetData(), view.GetLength());
        pos += view.GetLength();
        remaining -= view.GetLength();
    }
    return crc ^ 0xFFFFFFFF;
}

bool PNGFile::ReadChunkData(const Chunk& chunk, uint32 maxSize, Buffer& output)
{
    const uint64 fileSize = obj->GetData().GetSize();
    const uint64 start    = chunk.GetDataOffset();
    if (start >= fileSize) {
        return false;
    }
    // a truncated chunk: use what is in the file
    const uint64 size = std::min<uint64>({ static_cast<uint64>(chunk.length), static_cast<uint64>(maxSize), fileSize - start });
    if (size == 0) {
        return false;
    }
    output = obj->GetData().CopyToBuffer(start, static_cast<uint32>(size), true);
    return output.IsValid();
}

bool PNGFile::ReadFixedSizeChunk(const Chunk& chunk, void* output, uint32 size)
{
    LocalString<256> tmp;
    if (chunk.length != size) {
        AddIssue(
              IssueType::Warning,
              tmp.Format("%s chunk at offset 0x%llX has an invalid length (%u, expected %u): ignored", chunk.name, chunk.offset, chunk.length, size));
        return false;
    }
    if (chunk.truncated) {
        return false;
    }
    auto view = obj->GetData().Get(chunk.GetDataOffset(), size, true);
    if (view.GetLength() < size) {
        return false;
    }
    memcpy(output, view.GetData(), size);
    return true;
}

bool PNGFile::Update()
{
    Reset();

    auto& data            = obj->GetData();
    const uint64 fileSize = data.GetSize();
    LocalString<256> tmp;

    uint64 signature = 0;
    if (!data.Copy<uint64>(0, signature) || signature != PNG_SIGNATURE) {
        AddIssue(IssueType::Error, "Invalid PNG signature");
        return false;
    }

    uint64 offset       = PNG_SIGNATURE_SIZE;
    uint32 previousType = 0;
    imageEndOffset      = offset;

    while (offset < fileSize) {
        if (chunks.size() >= MAX_CHUNKS) {
            AddIssue(IssueType::Warning, tmp.Format("Too many chunks: parsing stopped after %u chunks", MAX_CHUNKS));
            break;
        }

        ChunkHeader header{};
        if (fileSize - offset < sizeof(ChunkHeader) || !data.Copy<ChunkHeader>(offset, header)) {
            AddIssue(IssueType::Error, tmp.Format("Truncated chunk header at offset 0x%llX", offset));
            break;
        }

        Chunk chunk{};
        chunk.offset = offset;
        chunk.length = Endian::BigToNative(header.length);
        chunk.type   = Endian::BigToNative(header.type);
        memcpy(chunk.name, &header.type, CHUNK_TYPE_SIZE); // the bytes in file order
        chunk.name[4] = 0;

        if (!IsChunkTypeLetter(chunk.name[0]) || !IsChunkTypeLetter(chunk.name[1]) || !IsChunkTypeLetter(chunk.name[2]) ||
            !IsChunkTypeLetter(chunk.name[3])) {
            AddIssue(
                  IssueType::Error,
                  tmp.Format("Invalid chunk type (%02X %02X %02X %02X) at offset 0x%llX: parsing stopped", (uint8) chunk.name[0], (uint8) chunk.name[1],
                             (uint8) chunk.name[2], (uint8) chunk.name[3], offset));
            break;
        }
        if (chunk.length > CHUNK_MAX_LENGTH) {
            AddIssue(
                  IssueType::Error,
                  tmp.Format("%s chunk at offset 0x%llX has an invalid length (0x%X > 2^31-1): parsing stopped", chunk.name, offset, chunk.length));
            break;
        }

        if (chunk.GetSize() > fileSize - offset) {
            chunk.truncated = true;
            AddIssue(
                  IssueType::Error,
                  tmp.Format("%s chunk at offset 0x%llX is truncated (%llu bytes needed, %llu available)", chunk.name, offset, chunk.GetSize(), fileSize - offset));
        } else {
            uint32 crc = 0;
            data.Copy<uint32>(chunk.GetCrcOffset(), crc);
            chunk.crc         = Endian::BigToNative(crc);
            chunk.computedCrc = ComputeChunkCrc(chunk);
            if (!chunk.IsCrcValid()) {
                // decoders reject a critical chunk with a bad CRC, but only skip an ancillary one
                AddIssue(
                      chunk.IsCritical() ? IssueType::Error : IssueType::Warning,
                      tmp.Format("%s chunk at offset 0x%llX has an invalid CRC (stored 0x%08X, computed 0x%08X)", chunk.name, offset, chunk.crc, chunk.computedCrc));
            }
        }

        chunks.push_back(chunk);
        ParseChunk(static_cast<uint32>(chunks.size() - 1), previousType);
        previousType = chunk.type;

        if (chunk.truncated) {
            imageEndOffset = fileSize;
            break;
        }
        offset += chunk.GetSize();
        imageEndOffset = offset;
        if (chunk.type == ChunkType::IEND) {
            break;
        }
    }

    // what is left after the last chunk
    trailingDataSize = fileSize - imageEndOffset;
    if (trailingDataSize > 0) {
        if (hasIEND) {
            AddIssue(
                  IssueType::Warning,
                  tmp.Format(
                        "%llu bytes of data after IEND at offset 0x%llX (appended data: another file or a hidden payload?)", trailingDataSize, imageEndOffset));
        } else {
            AddIssue(IssueType::Error, tmp.Format("%llu bytes at offset 0x%llX could not be parsed as chunks", trailingDataSize, imageEndOffset));
        }
    }

    // structure checks
    if (!hasIHDR) {
        AddIssue(IssueType::Error, "IHDR chunk not found");
    }
    if (idatCount == 0) {
        AddIssue(IssueType::Error, "No IDAT chunk (the file has no image data)");
    }
    if (!hasIEND) {
        AddIssue(IssueType::Error, "IEND chunk not found (truncated or corrupted file)");
    }
    if (hasIHDR && GetColorType() == ColorType::Indexed && paletteEntries == 0) {
        AddIssue(IssueType::Error, "Indexed-color image without a PLTE chunk");
    }
    if (animation.has_value() && animation->numFrames != frameControlCount) {
        AddIssue(
              IssueType::Warning, tmp.Format("acTL declares %u frames, but the file has %u fcTL chunks", animation->numFrames, frameControlCount));
    }

    return hasIHDR;
}

void PNGFile::ParseChunk(uint32 index, uint32 previousType)
{
    const Chunk& chunk = chunks[index];
    LocalString<256> tmp;

    // ordering rules
    if (index == 0 && chunk.type != ChunkType::IHDR && chunk.type != ChunkType::CgBI) {
        AddIssue(IssueType::Error, tmp.Format("The first chunk is %s (IHDR is expected)", chunk.name));
    }

    // naming rules (the case of every letter is a property bit)
    const auto category = GetChunkCategory(chunk.type);
    if (category == ChunkCategory::Unknown && chunk.IsCritical() && chunk.type != ChunkType::CgBI) {
        AddIssue(
              IssueType::Error, tmp.Format("Unknown critical chunk %s at offset 0x%llX: a decoder must refuse to display the image", chunk.name, chunk.offset));
    }
    if (!chunk.IsReservedBitValid()) {
        AddIssue(IssueType::Warning, tmp.Format("%s chunk at offset 0x%llX: the reserved bit (case of the 3rd letter) is set", chunk.name, chunk.offset));
    }

    switch (chunk.type) {
    case ChunkType::IHDR:
        ParseIHDR(chunk);
        break;
    case ChunkType::PLTE:
        ParsePLTE(chunk);
        break;
    case ChunkType::IDAT:
        if (idatCount > 0 && previousType != ChunkType::IDAT) {
            AddIssue(IssueType::Error, tmp.Format("IDAT chunk at offset 0x%llX is not consecutive with the previous IDAT chunks", chunk.offset));
        }
        idatCount++;
        idatTotalSize += chunk.length;
        break;
    case ChunkType::IEND:
        hasIEND = true;
        if (chunk.length != 0) {
            AddIssue(IssueType::Warning, tmp.Format("IEND chunk carries %u byte(s) of data (it should be empty)", chunk.length));
        }
        break;
    case ChunkType::tRNS:
        ParseTRNS(chunk);
        break;
    case ChunkType::gAMA: {
        uint32 value = 0;
        if (ReadFixedSizeChunk(chunk, &value, sizeof(value))) {
            gamma = Endian::BigToNative(value);
        }
        break;
    }
    case ChunkType::sRGB: {
        uint8 value = 0;
        if (ReadFixedSizeChunk(chunk, &value, sizeof(value))) {
            srgbIntent = value;
        }
        break;
    }
    case ChunkType::iCCP: {
        Buffer buffer;
        if (ReadChunkData(chunk, MAX_KEYWORD_SIZE + 1, buffer)) {
            std::string name;
            ReadNullTerminated(buffer.GetData(), buffer.GetLength(), 0, name);
            iccProfileName = name;
        }
        break;
    }
    case ChunkType::pHYs: {
        PHYS value{};
        if (ReadFixedSizeChunk(chunk, &value, sizeof(value))) {
            value.pixelsPerUnitX = Endian::BigToNative(value.pixelsPerUnitX);
            value.pixelsPerUnitY = Endian::BigToNative(value.pixelsPerUnitY);
            physicalSize         = value;
        }
        break;
    }
    case ChunkType::tIME: {
        TIME value{};
        if (ReadFixedSizeChunk(chunk, &value, sizeof(value))) {
            value.year   = Endian::BigToNative(value.year);
            lastModified = value;
        }
        break;
    }
    case ChunkType::tEXt:
    case ChunkType::zTXt:
    case ChunkType::iTXt:
        ParseText(chunk, index);
        break;
    case ChunkType::eXIf:
        exifSize = chunk.length;
        break;
    case ChunkType::acTL: {
        ACTL value{};
        if (idatCount > 0) {
            AddIssue(IssueType::Warning, "acTL chunk after the image data (APNG decoders will show a static image)");
        }
        if (ReadFixedSizeChunk(chunk, &value, sizeof(value))) {
            value.numFrames = Endian::BigToNative(value.numFrames);
            value.numPlays  = Endian::BigToNative(value.numPlays);
            animation       = value;
        }
        break;
    }
    case ChunkType::fcTL:
        frameControlCount++;
        break;
    case ChunkType::CgBI:
        isAppleCgBI = true;
        AddIssue(
              IssueType::Warning,
              "Apple CgBI chunk: iOS 'optimized' PNG (BGRA pixels, raw deflate data, premultiplied alpha) - standard decoders can not display it");
        break;
    default:
        break;
    }
}

void PNGFile::ParseIHDR(const Chunk& chunk)
{
    LocalString<256> tmp;

    if (hasIHDR) {
        AddIssue(IssueType::Error, tmp.Format("Duplicate IHDR chunk at offset 0x%llX: ignored", chunk.offset));
        return;
    }
    // only the Apple CgBI chunk may come before IHDR
    if (!chunks.empty() && &chunk != &chunks[0] && !(isAppleCgBI && &chunk == &chunks[1])) {
        AddIssue(IssueType::Error, tmp.Format("IHDR chunk at offset 0x%llX is not the first chunk", chunk.offset));
    }

    IHDR value{};
    if (!ReadFixedSizeChunk(chunk, &value, sizeof(value))) {
        return;
    }

    ihdr        = value;
    ihdr.width  = Endian::BigToNative(value.width);
    ihdr.height = Endian::BigToNative(value.height);
    hasIHDR     = true;

    if (ihdr.width == 0 || ihdr.width > CHUNK_MAX_LENGTH) {
        AddIssue(IssueType::Error, tmp.Format("Invalid image width (%u)", ihdr.width));
    }
    if (ihdr.height == 0 || ihdr.height > CHUNK_MAX_LENGTH) {
        AddIssue(IssueType::Error, tmp.Format("Invalid image height (%u)", ihdr.height));
    }

    // allowed bit depths for every color type (PNG specification, table 11.1)
    bool validBitDepth = false;
    const auto bd      = ihdr.bitDepth;
    switch (GetColorType()) {
    case ColorType::Grayscale:
        validBitDepth = bd == 1 || bd == 2 || bd == 4 || bd == 8 || bd == 16;
        break;
    case ColorType::Indexed:
        validBitDepth = bd == 1 || bd == 2 || bd == 4 || bd == 8;
        break;
    case ColorType::RGB:
    case ColorType::GrayscaleAlpha:
    case ColorType::RGBA:
        validBitDepth = bd == 8 || bd == 16;
        break;
    default:
        AddIssue(IssueType::Error, tmp.Format("Invalid color type (%u)", ihdr.colorType));
        validBitDepth = true; // already reported
        break;
    }
    if (!validBitDepth) {
        AddIssue(IssueType::Error, tmp.Format("Bit depth %u is not allowed for the %s color type", bd, GetColorTypeName().data()));
    }
    if (ihdr.compressionMethod != 0) {
        AddIssue(IssueType::Error, tmp.Format("Unknown compression method (%u)", ihdr.compressionMethod));
    }
    if (ihdr.filterMethod != 0) {
        AddIssue(IssueType::Error, tmp.Format("Unknown filter method (%u)", ihdr.filterMethod));
    }
    if (ihdr.interlaceMethod > 1) {
        AddIssue(IssueType::Error, tmp.Format("Unknown interlace method (%u)", ihdr.interlaceMethod));
    }
}

void PNGFile::ParsePLTE(const Chunk& chunk)
{
    LocalString<256> tmp;

    if (paletteEntries > 0) {
        AddIssue(IssueType::Error, tmp.Format("Duplicate PLTE chunk at offset 0x%llX", chunk.offset));
    }
    if (idatCount > 0) {
        AddIssue(IssueType::Error, "PLTE chunk after the image data (IDAT)");
    }
    if (chunk.length == 0 || chunk.length % 3 != 0 || chunk.length > MAX_PALETTE_SIZE * 3) {
        AddIssue(IssueType::Error, tmp.Format("PLTE chunk has an invalid length (%u: a multiple of 3, at most 768)", chunk.length));
    }

    paletteEntries = std::min<uint32>(chunk.length / 3, MAX_PALETTE_SIZE);

    if (hasIHDR) {
        if (GetColorType() == ColorType::Grayscale || GetColorType() == ColorType::GrayscaleAlpha) {
            AddIssue(IssueType::Error, "PLTE chunk is not allowed for grayscale images");
        } else if (GetColorType() == ColorType::Indexed && ihdr.bitDepth < 8 && paletteEntries > (1U << ihdr.bitDepth)) {
            AddIssue(
                  IssueType::Warning,
                  tmp.Format("PLTE has %u entries, more than the %u allowed by the bit depth (%u)", paletteEntries, 1U << ihdr.bitDepth, ihdr.bitDepth));
        }
    }
}

void PNGFile::ParseTRNS(const Chunk& chunk)
{
    LocalString<256> tmp;

    hasTransparency = true;
    if (idatCount > 0) {
        AddIssue(IssueType::Error, "tRNS chunk after the image data (IDAT)");
    }
    if (!hasIHDR) {
        return;
    }

    switch (GetColorType()) {
    case ColorType::Grayscale:
        if (chunk.length != 2)
            AddIssue(IssueType::Warning, tmp.Format("tRNS chunk has an invalid length for a grayscale image (%u, expected 2)", chunk.length));
        break;
    case ColorType::RGB:
        if (chunk.length != 6)
            AddIssue(IssueType::Warning, tmp.Format("tRNS chunk has an invalid length for an RGB image (%u, expected 6)", chunk.length));
        break;
    case ColorType::Indexed:
        if (paletteEntries == 0)
            AddIssue(IssueType::Error, "tRNS chunk before PLTE");
        else if (chunk.length > paletteEntries)
            AddIssue(IssueType::Warning, tmp.Format("tRNS chunk has more entries (%u) than the palette (%u)", chunk.length, paletteEntries));
        break;
    default:
        AddIssue(IssueType::Error, "tRNS chunk is not allowed for images that have an alpha channel");
        break;
    }
}

void PNGFile::ParseText(const Chunk& chunk, uint32 index)
{
    LocalString<256> tmp;
    Buffer buffer;
    if (!ReadChunkData(chunk, MAX_TEXT_CHUNK_READ, buffer)) {
        AddIssue(IssueType::Warning, tmp.Format("%s chunk at offset 0x%llX is empty", chunk.name, chunk.offset));
        return;
    }

    const uint8* p      = buffer.GetData();
    const size_t size   = buffer.GetLength();
    const bool partRead = buffer.GetLength() < chunk.length; // only the beginning of a huge chunk was read

    TextEntry entry;
    entry.chunkIndex = index;

    // keyword (1 to 79 Latin-1 characters) + NUL
    size_t pos = ReadNullTerminated(p, size, 0, entry.keyword);
    if (entry.keyword.empty() || entry.keyword.size() > MAX_KEYWORD_SIZE) {
        AddIssue(
              IssueType::Warning,
              tmp.Format("%s chunk at offset 0x%llX has an invalid keyword length (%u)", chunk.name, chunk.offset, (uint32) entry.keyword.size()));
    }

    bool compressed      = false;
    uint8 compressMethod = 0;
    if (chunk.type == ChunkType::zTXt) {
        compressed     = true;
        compressMethod = pos < size ? p[pos] : 0;
        pos++;
    } else if (chunk.type == ChunkType::iTXt) {
        compressed     = pos < size && p[pos] != 0;
        compressMethod = pos + 1 < size ? p[pos + 1] : 0;
        pos += 2;
        if (pos < size) {
            pos = ReadNullTerminated(p, size, pos, entry.language);
        }
        if (pos < size) {
            pos = ReadNullTerminated(p, size, pos, entry.translatedKeyword);
        }
    }

    if (compressed && compressMethod != 0) {
        AddIssue(IssueType::Warning, tmp.Format("%s chunk at offset 0x%llX uses an unknown compression method (%u)", chunk.name, chunk.offset, compressMethod));
    }

    entry.compressed = compressed;
    if (pos < size) {
        if (compressed) {
            entry.decodeFailed = !InflateText(p + pos, size - pos, entry.text, entry.textTruncated);
            if (entry.decodeFailed && !partRead) {
                AddIssue(IssueType::Warning, tmp.Format("%s chunk at offset 0x%llX: the compressed text is corrupted", chunk.name, chunk.offset));
            }
        } else {
            const size_t length = std::min<size_t>(size - pos, MAX_TEXT_SIZE);
            entry.text.assign(reinterpret_cast<const char*>(p + pos), length);
            entry.textTruncated = length < size - pos || partRead;
        }
    }

    texts.push_back(std::move(entry));
}

std::string_view PNGFile::GetColorTypeName() const
{
    switch (GetColorType()) {
    case ColorType::Grayscale:
        return "Grayscale";
    case ColorType::RGB:
        return "RGB (truecolor)";
    case ColorType::Indexed:
        return "Indexed (palette)";
    case ColorType::GrayscaleAlpha:
        return "Grayscale + alpha";
    case ColorType::RGBA:
        return "RGBA (truecolor + alpha)";
    }
    return "Unknown";
}

uint32 PNGFile::GetChannelsCount() const
{
    switch (GetColorType()) {
    case ColorType::Grayscale:
    case ColorType::Indexed:
        return 1;
    case ColorType::GrayscaleAlpha:
        return 2;
    case ColorType::RGB:
        return 3;
    case ColorType::RGBA:
        return 4;
    }
    return 0;
}

uint32 PNGFile::GetBitsPerPixel() const
{
    return GetChannelsCount() * ihdr.bitDepth;
}

uint64 PNGFile::GetRawImageSize() const
{
    const uint64 bpp = GetBitsPerPixel();
    if (!hasIHDR || bpp == 0) {
        return 0;
    }
    if (ihdr.interlaceMethod == 0) {
        return FilteredImageSize(ihdr.width, ihdr.height, bpp);
    }

    // Adam7: 7 passes, each one a sub-image with its own rows (and filter bytes)
    constexpr uint32 adam7[7][4] = { { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 }, { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 } };
    uint64 total                 = 0;
    for (const auto& pass : adam7) {
        const uint64 w = ihdr.width > pass[0] ? (ihdr.width - pass[0] + pass[2] - 1) / pass[2] : 0;
        const uint64 h = ihdr.height > pass[1] ? (ihdr.height - pass[1] + pass[3] - 1) / pass[3] : 0;
        total += FilteredImageSize(w, h, bpp);
    }
    return total;
}

uint32 PNGFile::GetErrorsCount() const
{
    return static_cast<uint32>(std::count_if(issues.begin(), issues.end(), [](const Issue& i) { return i.type == IssueType::Error; }));
}

uint32 PNGFile::GetWarningsCount() const
{
    return static_cast<uint32>(std::count_if(issues.begin(), issues.end(), [](const Issue& i) { return i.type == IssueType::Warning; }));
}

ChunkCategory PNGFile::GetChunkCategory(uint32 type)
{
    switch (type) {
    case ChunkType::IHDR:
        return ChunkCategory::Header;
    case ChunkType::PLTE:
        return ChunkCategory::Palette;
    case ChunkType::IDAT:
        return ChunkCategory::ImageData;
    case ChunkType::IEND:
        return ChunkCategory::End;
    case ChunkType::tRNS:
    case ChunkType::cHRM:
    case ChunkType::gAMA:
    case ChunkType::iCCP:
    case ChunkType::sBIT:
    case ChunkType::sRGB:
    case ChunkType::cICP:
    case ChunkType::mDCV:
    case ChunkType::cLLI:
        return ChunkCategory::ColorSpace;
    case ChunkType::tEXt:
    case ChunkType::zTXt:
    case ChunkType::iTXt:
        return ChunkCategory::Text;
    case ChunkType::bKGD:
    case ChunkType::hIST:
    case ChunkType::pHYs:
    case ChunkType::sPLT:
    case ChunkType::eXIf:
    case ChunkType::tIME:
        return ChunkCategory::Metadata;
    case ChunkType::acTL:
    case ChunkType::fcTL:
    case ChunkType::fdAT:
        return ChunkCategory::Animation;
    }
    return ChunkCategory::Unknown;
}

std::string_view PNGFile::GetChunkCategoryName(ChunkCategory category)
{
    switch (category) {
    case ChunkCategory::Header:
        return "Header";
    case ChunkCategory::Palette:
        return "Palette";
    case ChunkCategory::ImageData:
        return "Image data";
    case ChunkCategory::End:
        return "End";
    case ChunkCategory::ColorSpace:
        return "Color";
    case ChunkCategory::Text:
        return "Text";
    case ChunkCategory::Metadata:
        return "Metadata";
    case ChunkCategory::Animation:
        return "Animation";
    case ChunkCategory::Unknown:
        return "Unknown";
    }
    return "Unknown";
}

std::string_view PNGFile::GetChunkDescription(uint32 type)
{
    switch (type) {
    case ChunkType::IHDR:
        return "Image header";
    case ChunkType::PLTE:
        return "Palette";
    case ChunkType::IDAT:
        return "Image data (zlib)";
    case ChunkType::IEND:
        return "Image trailer";
    case ChunkType::tRNS:
        return "Transparency";
    case ChunkType::cHRM:
        return "Primary chromaticities";
    case ChunkType::gAMA:
        return "Image gamma";
    case ChunkType::iCCP:
        return "Embedded ICC profile";
    case ChunkType::sBIT:
        return "Significant bits";
    case ChunkType::sRGB:
        return "Standard RGB color space";
    case ChunkType::cICP:
        return "Coding-independent code points";
    case ChunkType::mDCV:
        return "Mastering display color volume";
    case ChunkType::cLLI:
        return "Content light level";
    case ChunkType::tEXt:
        return "Text";
    case ChunkType::zTXt:
        return "Compressed text";
    case ChunkType::iTXt:
        return "International text";
    case ChunkType::bKGD:
        return "Background color";
    case ChunkType::hIST:
        return "Palette histogram";
    case ChunkType::pHYs:
        return "Physical pixel dimensions";
    case ChunkType::sPLT:
        return "Suggested palette";
    case ChunkType::eXIf:
        return "EXIF metadata";
    case ChunkType::tIME:
        return "Last modification time";
    case ChunkType::acTL:
        return "APNG animation control";
    case ChunkType::fcTL:
        return "APNG frame control";
    case ChunkType::fdAT:
        return "APNG frame data";
    case ChunkType::CgBI:
        return "Apple CgBI (iOS optimized PNG)";
    case ChunkType::iDOT:
        return "Apple decoding hints";
    case ChunkType::npTc:
        return "Android 9-patch";
    }
    return "";
}

GView::Utils::JsonBuilderInterface* PNGFile::GetSmartAssistantContext(const std::string_view& prompt, std::string_view displayPrompt)
{
    auto builder = GView::Utils::JsonBuilderInterface::Create();
    builder->AddU16String("Name", obj->GetName());
    builder->AddUInt("ContentSize", obj->GetData().GetSize());
    builder->AddUInt("Width", ihdr.width);
    builder->AddUInt("Height", ihdr.height);
    builder->AddUInt("BitDepth", ihdr.bitDepth);
    builder->AddString("ColorType", GetColorTypeName());
    builder->AddBool("Interlaced", ihdr.interlaceMethod == 1);
    builder->AddUInt("Chunks", chunks.size());
    builder->AddUInt("IDATChunks", idatCount);
    builder->AddUInt("TrailingDataSize", trailingDataSize);
    builder->AddBool("Animated", animation.has_value());

    std::vector<std::string> chunkNames;
    for (const auto& c : chunks) {
        if (c.type != ChunkType::IDAT) {
            chunkNames.emplace_back(c.name);
        }
    }
    builder->AddStringArray("ChunkTypes", chunkNames);

    std::vector<std::string> keywords;
    for (const auto& t : texts) {
        keywords.push_back(t.keyword);
    }
    builder->AddStringArray("TextKeywords", keywords);

    std::vector<std::string> problems;
    for (const auto& i : issues) {
        problems.push_back(i.text);
    }
    builder->AddStringArray("Issues", problems);
    return builder;
}
