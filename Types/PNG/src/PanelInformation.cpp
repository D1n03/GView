#include "png.hpp"

using namespace GView::Type::PNG;
using namespace AppCUI::Controls;

namespace
{
constexpr size_t MAX_DISPLAYED_TEXT = 256;

// a text chunk value on one row: Latin-1 (tEXt, zTXt) or UTF-8 (iTXt) to UTF-8, control characters replaced
std::u8string ToDisplayText(std::string_view text, bool isUtf8)
{
    std::u8string result;
    result.reserve(std::min(text.size(), MAX_DISPLAYED_TEXT) + 4);
    for (const unsigned char c : text) {
        // cut only before a character (never inside an UTF-8 sequence)
        if (result.size() >= MAX_DISPLAYED_TEXT && (c & 0xC0) != 0x80) {
            result += u8"...";
            break;
        }
        if (c == '\n' || c == '\r' || c == '\t') {
            result.push_back(u8' ');
        } else if (c < 0x20 || c == 0x7F) {
            result.push_back(u8'.');
        } else if (c < 0x80 || isUtf8) {
            result.push_back(static_cast<char8_t>(c));
        }
        else {
            // Latin-1 -> UTF-8
            result.push_back(static_cast<char8_t>(0xC0 | (c >> 6)));
            result.push_back(static_cast<char8_t>(0x80 | (c & 0x3F)));
        }
    }
    return result;
}

std::string_view GetRenderingIntentName(uint8 intent)
{
    switch (intent) {
    case 0:
        return "Perceptual";
    case 1:
        return "Relative colorimetric";
    case 2:
        return "Saturation";
    case 3:
        return "Absolute colorimetric";
    }
    return "Unknown";
}
} // namespace

Panels::Information::Information(Reference<PNGFile> _png) : TabPage("&Information")
{
    png     = _png;
    general = Factory::ListView::Create(this, "x:0,y:0,w:100%,h:10", { "n:Field,w:24", "n:Value,w:100" }, ListViewFlags::None);
    issues  = Factory::ListView::Create(this, "x:0,y:21,w:100%,h:10", { "n:Info,w:200" }, ListViewFlags::HideColumns);

    this->Update();
}

void Panels::Information::UpdateGeneralInformation()
{
    LocalString<256> tmp;
    NumericFormatter n;
    const NumericFormat thousands{ NumericFormatFlags::None, 10, 3, ',' };

    general->DeleteAllItems();

    // file
    general->AddItem("File").SetType(ListViewItem::Type::Category);
    general->AddItem({ "Size", tmp.Format("%s bytes", n.ToString(png->obj->GetData().GetSize(), thousands).data()) });
    general->AddItem({ "Chunks", tmp.Format("%u (%u IDAT)", (uint32) png->chunks.size(), png->idatCount) });
    if (png->isAppleCgBI) {
        general->AddItem({ "Variant", "Apple CgBI (iOS optimized PNG)" }).SetType(ListViewItem::Type::WarningInformation);
    }

    // IHDR
    if (png->hasIHDR) {
        const auto& h = png->ihdr;
        general->AddItem("Image (IHDR)").SetType(ListViewItem::Type::Category);
        general->AddItem({ "Dimensions", tmp.Format("%u x %u", h.width, h.height) }).SetType(ListViewItem::Type::Emphasized_1);
        general->AddItem({ "Bit depth", tmp.Format("%u", h.bitDepth) });
        general->AddItem({ "Color type", tmp.Format("%s (%u)", png->GetColorTypeName().data(), h.colorType) });
        general->AddItem({ "Bits per pixel", tmp.Format("%u", png->GetBitsPerPixel()) });
        general->AddItem({ "Compression", tmp.Format("%u (%s)", h.compressionMethod, h.compressionMethod == 0 ? "deflate" : "unknown") });
        general->AddItem({ "Filter", tmp.Format("%u (%s)", h.filterMethod, h.filterMethod == 0 ? "adaptive" : "unknown") });
        general->AddItem(
              { "Interlace",
                tmp.Format("%u (%s)", h.interlaceMethod, h.interlaceMethod == 0 ? "none" : (h.interlaceMethod == 1 ? "Adam7" : "unknown")) });
        if (png->paletteEntries > 0) {
            general->AddItem({ "Palette", tmp.Format("%u entries", png->paletteEntries) });
        }
        if (png->hasTransparency) {
            general->AddItem({ "Transparency", "tRNS chunk" });
        }
    }

    // image data
    general->AddItem("Image data").SetType(ListViewItem::Type::Category);
    general->AddItem({ "Compressed size", tmp.Format("%s bytes in %u IDAT chunks", n.ToString(png->idatTotalSize, thousands).data(), png->idatCount) });
    if (const auto raw = png->GetRawImageSize(); raw > 0) {
        general->AddItem({ "Raw size", tmp.Format("%s bytes (filtered scanlines)", n.ToString(raw, thousands).data()) });
        general->AddItem({ "Compression ratio", tmp.Format("%.2f%%", (double) png->idatTotalSize * 100.0 / (double) raw) });
    }

    // color space
    if (png->gamma.has_value() || png->srgbIntent.has_value() || png->iccProfileName.has_value()) {
        general->AddItem("Color").SetType(ListViewItem::Type::Category);
        if (png->gamma.has_value()) {
            general->AddItem({ "Gamma", tmp.Format("%.5f (gAMA = %u)", (double) png->gamma.value() / 100000.0, png->gamma.value()) });
        }
        if (png->srgbIntent.has_value()) {
            general->AddItem({ "sRGB intent", tmp.Format("%s (%u)", GetRenderingIntentName(png->srgbIntent.value()).data(), png->srgbIntent.value()) });
        }
        if (png->iccProfileName.has_value()) {
            general->AddItem({ "ICC profile", ToDisplayText(png->iccProfileName.value(), false) });
        }
    }

    // metadata
    if (png->physicalSize.has_value() || png->lastModified.has_value() || png->exifSize > 0) {
        general->AddItem("Metadata").SetType(ListViewItem::Type::Category);
        if (png->physicalSize.has_value()) {
            const auto& p = png->physicalSize.value();
            if (p.unit == 1) {
                general->AddItem(
                      { "Physical size",
                        tmp.Format(
                              "%u x %u pixels/meter (%.0f x %.0f DPI)",
                              p.pixelsPerUnitX,
                              p.pixelsPerUnitY,
                              p.pixelsPerUnitX * 0.0254,
                              p.pixelsPerUnitY * 0.0254) });

            } else {
                general->AddItem({ "Aspect ratio", tmp.Format("%u : %u", p.pixelsPerUnitX, p.pixelsPerUnitY) });
            }
        }
        if (png->lastModified.has_value()) {
            const auto& t = png->lastModified.value();
            general->AddItem({ "Last modified", tmp.Format("%04u-%02u-%02u %02u:%02u:%02u", t.year, t.month, t.day, t.hour, t.minute, t.second) });
        }
        if (png->exifSize > 0) {
            general->AddItem({ "EXIF", tmp.Format("%u bytes (eXIf chunk)", png->exifSize) });
        }
    }

    // APNG
    if (png->animation.has_value()) {
        const auto& a = png->animation.value();
        general->AddItem("Animation (APNG)").SetType(ListViewItem::Type::Category);
        general->AddItem({ "Frames", tmp.Format("%u (%u fcTL chunks)", a.numFrames, png->frameControlCount) });
        if (a.numPlays == 0) {
            general->AddItem({ "Plays", "infinite" });
        } else {
            general->AddItem({ "Plays", tmp.Format("%u", a.numPlays) });
        }
    }

    // text chunks
    if (!png->texts.empty()) {
        general->AddItem("Text").SetType(ListViewItem::Type::Category);
        for (const auto& t : png->texts) {
            const auto& chunk = png->chunks[t.chunkIndex];
            const bool isUtf8 = chunk.type == ChunkType::iTXt;
            std::u8string value;
            if (t.decodeFailed) {
                value = u8"<the compressed text can not be inflated>";
            } else {
                value = ToDisplayText(t.text, isUtf8);
            }
            if (t.textTruncated) {
                value += u8" [truncated]";
            }
            auto item = general->AddItem({ ToDisplayText(t.keyword, false), value });
            if (t.decodeFailed) {
                item.SetType(ListViewItem::Type::WarningInformation);
            } else if (t.compressed) {
                item.SetType(ListViewItem::Type::Emphasized_2);
            }
        }
    }

    // after the image: appended data
    if (png->trailingDataSize > 0) {
        general->AddItem("After the image").SetType(ListViewItem::Type::Category);
        general
              ->AddItem(
                    { png->hasIEND ? "Data after IEND" : "Unparsed data",
                      tmp.Format("%s bytes at offset 0x%llX", n.ToString(png->trailingDataSize, thousands).data(), png->imageEndOffset) })
              .SetType(ListViewItem::Type::WarningInformation);
    }
}

void Panels::Information::UpdateIssues()
{
    issues->DeleteAllItems();

    for (const auto type : { IssueType::Error, IssueType::Warning }) {
        bool first = true;
        for (const auto& issue : png->issues) {
            if (issue.type != type) {
                continue;
            }
            if (first) {
                issues->AddItem(type == IssueType::Error ? "Errors" : "Warnings").SetType(ListViewItem::Type::Category);
                first = false;
            }
            auto item = issues->AddItem(issue.text);
            item.SetType(type == IssueType::Error ? ListViewItem::Type::ErrorInformation : ListViewItem::Type::WarningInformation);
            item.SetXOffset(2);
        }
    }

    issues->SetVisible(!png->issues.empty());
}

void Panels::Information::RecomputePanelsPositions()
{
    if (!general.IsValid() || !issues.IsValid()) {
        return;
    }

    const int w = this->GetWidth();
    const int h = this->GetHeight();

    if (!issues->IsVisible()) {
        general->MoveTo(0, 0);
        general->Resize(w, h);
        return;
    }

    // the issues list gets the rows it needs, but at most half of the panel
    const int issuesHeight = std::min<int>(static_cast<int>(issues->GetItemsCount()) + 2, std::max<int>(h / 2, 4));
    general->MoveTo(0, 0);
    general->Resize(w, std::max<int>(h - issuesHeight, 1));
    issues->MoveTo(0, h - issuesHeight);
    issues->Resize(w, issuesHeight);
}

void Panels::Information::Update()
{
    UpdateGeneralInformation();
    UpdateIssues();
    RecomputePanelsPositions();
}
