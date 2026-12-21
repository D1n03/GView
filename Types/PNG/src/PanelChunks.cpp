#include "png.hpp"

using namespace GView::Type::PNG;
using namespace AppCUI::Controls;
using namespace AppCUI::Input;

namespace
{
constexpr int32 CMD_GOTO   = 1;
constexpr int32 CMD_SELECT = 2;
} // namespace

Panels::Chunks::Chunks(Reference<PNGFile> _png, Reference<GView::View::WindowInterface> _win) : TabPage("C&hunks")
{
    png = _png;
    win = _win;

    list = Factory::ListView::Create(
          this,
          "d:c",
          { "n:#,a:r,w:6",
            "n:Type,w:6",
            "n:Offset,a:r,w:12",
            "n:Length,a:r,w:12",
            "n:CRC,w:10",
            "n:Status,w:10",
            "n:Category,w:12",
            "n:Properties,w:34",
            "n:Description,w:36" },
          ListViewFlags::None);

    Update();
}

void Panels::Chunks::Update()
{
    LocalString<128> tmp;
    NumericFormatter n;

    list->DeleteAllItems();

    uint32 index = 0;
    for (auto& chunk : png->chunks) {
        auto item = list->AddItem({ tmp.Format("%u", index) });
        item.SetText(1, chunk.name);
        item.SetText(2, tmp.Format("0x%llX", chunk.offset));
        item.SetText(3, n.ToString(chunk.length, { NumericFormatFlags::None, 10, 3, ',' }));
        item.SetText(4, tmp.Format("%08X", chunk.crc));

        if (chunk.truncated) {
            item.SetText(5, "Truncated");
        } else if (chunk.IsCrcValid()) {
            item.SetText(5, "OK");
        } else {
            item.SetText(5, tmp.Format("Bad (%08X)", chunk.computedCrc));
        }

        const auto category = PNGFile::GetChunkCategory(chunk.type);
        item.SetText(6, PNGFile::GetChunkCategoryName(category));
        item.SetText(
              7,
              tmp.Format(
                    "%s, %s, %s",
                    chunk.IsCritical() ? "critical" : "ancillary",
                    chunk.IsPublic() ? "public" : "private",
                    chunk.IsSafeToCopy() ? "safe to copy" : "unsafe to copy"));
        item.SetText(8, PNGFile::GetChunkDescription(chunk.type));

        if (chunk.truncated || !chunk.IsCrcValid()) {
            item.SetType(ListViewItem::Type::ErrorInformation);
        } else if (category == ChunkCategory::Unknown) {
            item.SetType(ListViewItem::Type::Emphasized_2);
        } else if (chunk.IsCritical()) {
            item.SetType(ListViewItem::Type::Emphasized_1);
        }

        item.SetData<Chunk>(&chunk);
        index++;
    }
}

void Panels::Chunks::GoToSelectedChunk()
{
    auto chunk = list->GetCurrentItem().GetData<Chunk>();
    if (chunk.IsValid()) {
        win->GetCurrentView()->GoTo(chunk->offset);
    }
}

void Panels::Chunks::SelectCurrentChunk()
{
    auto chunk = list->GetCurrentItem().GetData<Chunk>();
    if (!chunk.IsValid()) {
        return;
    }
    const uint64 fileSize = png->obj->GetData().GetSize();
    win->GetCurrentView()->Select(chunk->offset, std::min<uint64>(chunk->GetSize(), fileSize - chunk->offset));
}

bool Panels::Chunks::OnUpdateCommandBar(AppCUI::Application::CommandBar& commandBar)
{
    commandBar.SetCommand(Key::Enter, "GoTo", CMD_GOTO);
    commandBar.SetCommand(PANEL_KEYS.Select.Key, "Select", CMD_SELECT);
    return true;
}

bool Panels::Chunks::OnEvent(Reference<Control> ctrl, Event evnt, int controlID)
{
    if (TabPage::OnEvent(ctrl, evnt, controlID)) {
        return true;
    }
    if (evnt == Event::ListViewItemPressed) {
        GoToSelectedChunk();
        return true;
    }
    if (evnt == Event::Command) {
        switch (controlID) {
        case CMD_GOTO:
            GoToSelectedChunk();
            return true;
        case CMD_SELECT:
            SelectCurrentChunk();
            return true;
        }
    }
    return false;
}
