#include "png.hpp"

using namespace GView::Type::PNG;
using namespace AppCUI::Graphics;

namespace
{
// bookmarks: jump to them from the buffer viewer
constexpr uint8 BOOKMARK_IHDR       = 1;
constexpr uint8 BOOKMARK_PLTE       = 2;
constexpr uint8 BOOKMARK_FIRST_IDAT = 3;
constexpr uint8 BOOKMARK_IEND       = 4;
constexpr uint8 BOOKMARK_TRAILING   = 5;

constexpr ColorPair COLOR_CHUNK_HEADER = ColorPair{ Color::White, Color::DarkGreen }; // length + type
constexpr ColorPair COLOR_CRC_OK       = ColorPair{ Color::Black, Color::Silver };
constexpr ColorPair COLOR_CRC_BAD      = ColorPair{ Color::White, Color::DarkRed };

ColorPair GetChunkColor(const Chunk& chunk, uint32 idatIndex)
{
    if (!chunk.IsCrcValid()) {
        return ColorPair{ Color::Red, Color::DarkBlue };
    }

    switch (PNGFile::GetChunkCategory(chunk.type)) {
    case ChunkCategory::Header:
        return ColorPair{ Color::Yellow, Color::DarkBlue };
    case ChunkCategory::Palette:
        return ColorPair{ Color::Pink, Color::DarkBlue };
    case ChunkCategory::ImageData:
        // consecutive IDAT chunks alternate their color, so that they can be told apart
        return (idatIndex % 2) == 0 ? ColorPair{ Color::Aqua, Color::DarkBlue } : ColorPair{ Color::Teal, Color::DarkBlue };
    case ChunkCategory::End:
        return ColorPair{ Color::Magenta, Color::DarkBlue };
    case ChunkCategory::ColorSpace:
        return ColorPair{ Color::Olive, Color::DarkBlue };
    case ChunkCategory::Text:
        return ColorPair{ Color::Green, Color::DarkBlue };
    case ChunkCategory::Metadata:
        return ColorPair{ Color::Silver, Color::DarkBlue };
    case ChunkCategory::Animation:
        return ColorPair{ Color::White, Color::DarkBlue };
    case ChunkCategory::Unknown:
        break;
    }
    return ColorPair{ Color::Gray, Color::DarkBlue };
}
} // namespace

void PNGFile::UpdateBufferViewZones(GView::View::BufferViewer::Settings& settings)
{
    const uint64 fileSize = obj->GetData().GetSize();
    LocalString<64> name;

    settings.AddZone(0, std::min<uint64>(PNG_SIGNATURE_SIZE, fileSize), ColorPair{ Color::Magenta, Color::DarkBlue }, "Signature");

    uint32 idatIndex = 0;
    bool firstIDAT   = true;
    for (const auto& chunk : chunks) {
        // a truncated chunk ends with the file
        const uint64 size = std::min<uint64>(chunk.GetSize(), fileSize - chunk.offset);

        if (chunk.type == ChunkType::IDAT) {
            name.Format("IDAT #%u", idatIndex);
        } else {
            name.Format("%s", chunk.name);
        }
        if (chunk.truncated) {
            name.Add(" (truncated)");
        } else if (!chunk.IsCrcValid()) {
            name.Add(" (bad CRC)");
        }

        settings.AddZone(chunk.offset, size, GetChunkColor(chunk, idatIndex), name);

        switch (chunk.type) {
        case ChunkType::IHDR:
            settings.AddBookmark(BOOKMARK_IHDR, chunk.offset);
            break;
        case ChunkType::PLTE:
            settings.AddBookmark(BOOKMARK_PLTE, chunk.offset);
            break;
        case ChunkType::IDAT:
            if (firstIDAT) {
                settings.AddBookmark(BOOKMARK_FIRST_IDAT, chunk.offset);
            }
            firstIDAT = false;
            idatIndex++;
            break;
        case ChunkType::IEND:
            settings.AddBookmark(BOOKMARK_IEND, chunk.offset);
            break;
        }
    }

    if (trailingDataSize > 0) {
        settings.AddZone(imageEndOffset, trailingDataSize, ColorPair{ Color::White, Color::DarkRed }, hasIEND ? "Data after IEND" : "Unparsed data");
        settings.AddBookmark(BOOKMARK_TRAILING, imageEndOffset);
    }
}

const Chunk* PNGFile::GetChunkAt(uint64 offset) const
{
    // the chunks are sorted by offset and do not overlap: binary search for the last chunk that starts at/before offset
    auto it = std::upper_bound(chunks.begin(), chunks.end(), offset, [](uint64 value, const Chunk& c) { return value < c.offset; });
    if (it == chunks.begin()) {
        return nullptr;
    }
    --it;
    if (offset - it->offset >= it->GetSize()) {
        return nullptr;
    }
    return &(*it);
}

bool PNGFile::GetColorForBuffer(uint64 offset, BufferView buf, GView::View::BufferViewer::BufferColor& result)
{
    const auto* chunk = GetChunkAt(offset);
    if (chunk == nullptr) {
        return false;
    }

    if (offset < chunk->GetDataOffset()) {
        result.start = offset;
        result.end   = chunk->GetDataOffset() - 1;
        result.color = COLOR_CHUNK_HEADER;
        return true;
    }

    if (!chunk->truncated && offset >= chunk->GetCrcOffset()) {
        result.start = offset;
        result.end   = chunk->GetCrcOffset() + CHUNK_CRC_SIZE - 1;
        result.color = chunk->IsCrcValid() ? COLOR_CRC_OK : COLOR_CRC_BAD;
        return true;
    }
    // the data: keep the color of the zone
    return false;
}
