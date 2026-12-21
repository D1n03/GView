#pragma once

#include "GView.hpp"

#include <algorithm>
#include <optional>

// PNG (Portable Network Graphics) type plugin
// Specification: https://www.w3.org/TR/png-3/

namespace GView::Type::PNG
{
inline GView::StandardPanelKeys PANEL_KEYS;

constexpr uint64 PNG_SIGNATURE      = 0x0A1A0A0D474E5089ULL;
constexpr uint32 PNG_SIGNATURE_SIZE = 8;

constexpr uint32 CHUNK_LENGTH_SIZE = 4;
constexpr uint32 CHUNK_TYPE_SIZE   = 4;
constexpr uint32 CHUNK_CRC_SIZE    = 4;
constexpr uint32 CHUNK_OVERHEAD    = CHUNK_LENGTH_SIZE + CHUNK_TYPE_SIZE + CHUNK_CRC_SIZE;
constexpr uint32 CHUNK_MAX_LENGTH  = 0x7FFFFFFF; // the length is limited to 2^31 - 1 by the specification

constexpr uint32 MAX_CHUNKS        = 1000000; // stop walking after this many chunks
constexpr uint32 MAX_TEXT_SIZE     = 0x10000; // keep (and inflate) at most 64 KB of every text chunk
constexpr uint32 MAX_KEYWORD_SIZE  = 79;      // tEXt / zTXt / iTXt / iCCP / sPLT keyword limit
constexpr uint32 MAX_PALETTE_SIZE  = 256;

// the chunk type as a number: the 4 ASCII letters in file order, most significant first ("IHDR" -> 0x49484452)
constexpr uint32 MakeChunkType(const char (&name)[5])
{
    return (static_cast<uint32>(static_cast<uint8>(name[0])) << 24) | (static_cast<uint32>(static_cast<uint8>(name[1])) << 16) |
           (static_cast<uint32>(static_cast<uint8>(name[2])) << 8) | static_cast<uint32>(static_cast<uint8>(name[3]));
}

namespace ChunkType
{
    // critical chunks
    constexpr uint32 IHDR = MakeChunkType("IHDR"); // image header
    constexpr uint32 PLTE = MakeChunkType("PLTE"); // palette
    constexpr uint32 IDAT = MakeChunkType("IDAT"); // image data (zlib stream, may be split over several chunks)
    constexpr uint32 IEND = MakeChunkType("IEND"); // image trailer

    // ancillary chunks - transparency and color space
    constexpr uint32 tRNS = MakeChunkType("tRNS");
    constexpr uint32 cHRM = MakeChunkType("cHRM");
    constexpr uint32 gAMA = MakeChunkType("gAMA");
    constexpr uint32 iCCP = MakeChunkType("iCCP");
    constexpr uint32 sBIT = MakeChunkType("sBIT");
    constexpr uint32 sRGB = MakeChunkType("sRGB");
    constexpr uint32 cICP = MakeChunkType("cICP");
    constexpr uint32 mDCV = MakeChunkType("mDCV");
    constexpr uint32 cLLI = MakeChunkType("cLLI");

    // ancillary chunks - text
    constexpr uint32 tEXt = MakeChunkType("tEXt");
    constexpr uint32 zTXt = MakeChunkType("zTXt");
    constexpr uint32 iTXt = MakeChunkType("iTXt");

    // ancillary chunks - miscellaneous
    constexpr uint32 bKGD = MakeChunkType("bKGD");
    constexpr uint32 hIST = MakeChunkType("hIST");
    constexpr uint32 pHYs = MakeChunkType("pHYs");
    constexpr uint32 sPLT = MakeChunkType("sPLT");
    constexpr uint32 eXIf = MakeChunkType("eXIf");
    constexpr uint32 tIME = MakeChunkType("tIME");

    // animated PNG (APNG)
    constexpr uint32 acTL = MakeChunkType("acTL");
    constexpr uint32 fcTL = MakeChunkType("fcTL");
    constexpr uint32 fdAT = MakeChunkType("fdAT");

    // well known non standard chunks
    constexpr uint32 CgBI = MakeChunkType("CgBI"); // Apple "optimized" PNG (iOS): not readable by standard decoders
    constexpr uint32 iDOT = MakeChunkType("iDOT"); // Apple: multithreaded decoding hints
    constexpr uint32 npTc = MakeChunkType("npTc"); // Android 9-patch
} // namespace ChunkType

#pragma pack(push, 1)
struct ChunkHeader {
    uint32 length; // big endian
    uint32 type;   // big endian
};

struct IHDR {
    uint32 width;  // big endian in the file (PNGFile::ihdr keeps the native value)
    uint32 height; // big endian in the file (PNGFile::ihdr keeps the native value)
    uint8 bitDepth;
    uint8 colorType;
    uint8 compressionMethod;
    uint8 filterMethod;
    uint8 interlaceMethod;
};

struct PHYS {
    uint32 pixelsPerUnitX; // big endian in the file
    uint32 pixelsPerUnitY; // big endian in the file
    uint8 unit;            // 0 = unknown (aspect ratio only), 1 = meter
};

struct TIME {
    uint16 year; // big endian in the file
    uint8 month;
    uint8 day;
    uint8 hour;
    uint8 minute;
    uint8 second;
};

struct ACTL {
    uint32 numFrames; // big endian in the file
    uint32 numPlays;  // big endian in the file (0 = infinite)
};
#pragma pack(pop)

static_assert(sizeof(ChunkHeader) == 8);
static_assert(sizeof(IHDR) == 13);
static_assert(sizeof(PHYS) == 9);
static_assert(sizeof(TIME) == 7);
static_assert(sizeof(ACTL) == 8);

enum class ColorType : uint8 {
    Grayscale      = 0,
    RGB            = 2,
    Indexed        = 3,
    GrayscaleAlpha = 4,
    RGBA           = 6,
};

enum class ChunkCategory : uint8 {
    Header,     // IHDR
    Palette,    // PLTE
    ImageData,  // IDAT
    End,        // IEND
    ColorSpace, // tRNS, cHRM, gAMA, iCCP, sBIT, sRGB, cICP, mDCV, cLLI
    Text,       // tEXt, zTXt, iTXt
    Metadata,   // bKGD, hIST, pHYs, sPLT, eXIf, tIME
    Animation,  // acTL, fcTL, fdAT
    Unknown,    // anything else (private / vendor chunks)
};

struct Chunk {
    uint64 offset;      // file offset of the chunk (of its length field)
    uint32 length;      // size of the data field
    uint32 type;        // see MakeChunkType
    char name[5];       // the 4 type letters (+ NUL)
    uint32 crc;         // CRC stored in the file
    uint32 computedCrc; // CRC computed over type + data
    bool truncated;     // the chunk goes past the end of the file

    inline uint64 GetDataOffset() const
    {
        return offset + CHUNK_LENGTH_SIZE + CHUNK_TYPE_SIZE;
    }
    inline uint64 GetCrcOffset() const
    {
        return GetDataOffset() + length;
    }
    inline uint64 GetSize() const
    {
        return static_cast<uint64>(length) + CHUNK_OVERHEAD;
    }
    inline bool IsCrcValid() const
    {
        return !truncated && crc == computedCrc;
    }
    // the case of each letter of the type is a property bit (PNG specification, 5.4 "Chunk naming conventions")
    inline bool IsCritical() const
    {
        return (name[0] & 0x20) == 0;
    }
    inline bool IsPublic() const
    {
        return (name[1] & 0x20) == 0;
    }
    inline bool IsReservedBitValid() const
    {
        return (name[2] & 0x20) == 0;
    }
    inline bool IsSafeToCopy() const
    {
        return (name[3] & 0x20) != 0;
    }
};

struct TextEntry {
    uint32 chunkIndex;             // index in PNGFile::chunks
    std::string keyword;           // Latin-1
    std::string language;          // iTXt only
    std::string translatedKeyword; // iTXt only (UTF-8)
    std::string text;              // Latin-1 (tEXt, zTXt) or UTF-8 (iTXt); inflated for compressed chunks
    bool compressed{ false };
    bool decodeFailed{ false }; // the compressed text could not be inflated
    bool textTruncated{ false }; // only the first MAX_TEXT_SIZE bytes are kept
};

enum class IssueType : uint8 { Error, Warning };

struct Issue {
    IssueType type;
    std::string text;
};

class PNGFile : public TypeInterface, public View::BufferViewer::PositionToColorInterface
{
  public:
    std::vector<Chunk> chunks;
    std::vector<TextEntry> texts;
    std::vector<Issue> issues;

    IHDR ihdr{}; // native endianness
    bool hasIHDR{ false };
    bool hasIEND{ false };
    uint32 paletteEntries{ 0 };
    bool hasTransparency{ false }; // tRNS
    std::optional<uint32> gamma;   // gAMA (gamma * 100000)
    std::optional<uint8> srgbIntent;
    std::optional<PHYS> physicalSize; // native endianness
    std::optional<TIME> lastModified; // native endianness
    std::optional<std::string> iccProfileName;
    std::optional<ACTL> animation; // native endianness
    uint32 frameControlCount{ 0 }; // fcTL
    uint32 exifSize{ 0 };          // eXIf
    uint32 idatCount{ 0 };
    uint64 idatTotalSize{ 0 };
    uint64 imageEndOffset{ 0 };   // first byte after the last parsed chunk (after IEND for a well formed file)
    uint64 trailingDataSize{ 0 }; // bytes after IEND (appended data)
    bool isAppleCgBI{ false };

    PNGFile()          = default;
    virtual ~PNGFile() = default;

    bool Update();

    inline ColorType GetColorType() const
    {
        return static_cast<ColorType>(ihdr.colorType);
    }
    std::string_view GetColorTypeName() const;
    uint32 GetChannelsCount() const;
    uint32 GetBitsPerPixel() const;
    uint64 GetRawImageSize() const; // size of the inflated IDAT stream (filtered scanlines), 0 if unknown
    uint32 GetErrorsCount() const;
    uint32 GetWarningsCount() const;

    static ChunkCategory GetChunkCategory(uint32 type);
    static std::string_view GetChunkCategoryName(ChunkCategory category);
    static std::string_view GetChunkDescription(uint32 type);

    Reference<GView::Utils::SelectionZoneInterface> selectionZoneInterface;
    void UpdateBufferViewZones(GView::View::BufferViewer::Settings& settings);
    const Chunk* GetChunkAt(uint64 offset) const;
    bool GetColorForBuffer(uint64 offset, BufferView buf, GView::View::BufferViewer::BufferColor& result) override;

    std::string_view GetTypeName() override
    {
        return "PNG";
    }
    void RunCommand(std::string_view) override
    {
    }
    bool UpdateKeys(KeyboardControlsInterface* interface) override
    {
        PANEL_KEYS.Register(interface, true, false);
        return true;
    }
    uint32 GetSelectionZonesCount() override
    {
        CHECK(selectionZoneInterface.IsValid(), 0, "");
        return selectionZoneInterface->GetSelectionZonesCount();
    }
    TypeInterface::SelectionZone GetSelectionZone(uint32 index) override
    {
        static auto d = TypeInterface::SelectionZone{ 0, 0 };
        CHECK(selectionZoneInterface.IsValid(), d, "");
        CHECK(index < selectionZoneInterface->GetSelectionZonesCount(), d, "");

        return selectionZoneInterface->GetSelectionZone(index);
    }
    GView::Utils::JsonBuilderInterface* GetSmartAssistantContext(const std::string_view& prompt, std::string_view displayPrompt) override;

  private:
    void Reset();
    void AddIssue(IssueType type, std::string_view text);
    uint32 ComputeChunkCrc(const Chunk& chunk);
    bool ReadChunkData(const Chunk& chunk, uint32 maxSize, Buffer& output);
    bool ReadFixedSizeChunk(const Chunk& chunk, void* output, uint32 size);
    void ParseChunk(uint32 index, uint32 previousType);
    void ParseIHDR(const Chunk& chunk);
    void ParsePLTE(const Chunk& chunk);
    void ParseTRNS(const Chunk& chunk);
    void ParseText(const Chunk& chunk, uint32 index);
};

namespace Panels
{
    class Information : public AppCUI::Controls::TabPage
    {
        Reference<PNGFile> png;
        Reference<AppCUI::Controls::ListView> general;
        Reference<AppCUI::Controls::ListView> issues;

        void UpdateGeneralInformation();
        void UpdateIssues();
        void RecomputePanelsPositions();

      public:
        Information(Reference<PNGFile> png);

        void Update();
        void OnAfterResize(int newWidth, int newHeight) override
        {
            RecomputePanelsPositions();
        }
    };

    class Chunks : public AppCUI::Controls::TabPage
    {
        Reference<PNGFile> png;
        Reference<GView::View::WindowInterface> win;
        Reference<AppCUI::Controls::ListView> list;

        void GoToSelectedChunk();
        void SelectCurrentChunk();

      public:
        Chunks(Reference<PNGFile> png, Reference<GView::View::WindowInterface> win);

        void Update();
        bool OnUpdateCommandBar(AppCUI::Application::CommandBar& commandBar) override;
        bool OnEvent(Reference<Control> ctrl, Event evnt, int controlID) override;
    };
} // namespace Panels
} // namespace GView::Type::PNG
