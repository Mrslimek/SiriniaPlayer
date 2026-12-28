#include "ui/list_header.hpp"

#include "render/scene/input_area.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/controls/glyph.h"
#include "ui/controls/separator.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "cursor-shape-v1-client-protocol.h"

#include <algorithm>

namespace mpdplayer {

  ListHeader::ListHeader(std::span<const ListColumnDef> columns, float trailingWidth, float contentWidth,
                         std::optional<std::pair<std::string, bool>> activeSort,
                         std::function<void(const std::string& field)> onSortClicked) {
    setDirection(FlexDirection::Vertical);
    setAlign(FlexAlign::Stretch);

    auto header = ui::row({.align = FlexAlign::Center, .gap = 12.0F, .paddingV = 6.0F, .paddingH = 12.0F});
    const auto clearSpacer = [](Box& box) { box.setFill(clearColorSpec()); };
    // Artwork-column spacer, matching the 36px row artwork box.
    header->addChild(ui::box({.width = 36.0F, .height = 36.0F, .configure = clearSpacer}));

    float fixedSum = 0.0F;
    int flexCount = 0;
    for (const ListColumnDef& def : columns) {
      if (def.width > 0.0F) {
        fixedSum += def.width;
      } else {
        ++flexCount;
      }
    }
    const float cellGaps = columns.size() > 1 ? 12.0F * static_cast<float>(columns.size() - 1) : 0.0F;
    // Exact row math (TrackRow): content width minus paddings, the
    // artwork spacer and the trailing buttons, so header and row
    // columns share identical cell boundaries at any window width.
    const float columnsArea = contentWidth - 72.0F - (trailingWidth + 12.0F);
    const float flexWidth =
        flexCount > 0 ? std::max(80.0F, (columnsArea - fixedSum - cellGaps) / static_cast<float>(flexCount)) : 0.0F;

    auto columnsRow = ui::row({.align = FlexAlign::Center, .gap = 12.0F, .flexGrow = 1.0F});
    Flex* columnsRaw = static_cast<Flex*>(header->addChild(std::move(columnsRow)));

    for (std::size_t i = 0; i < columns.size(); ++i) {
      const ListColumnDef& def = columns[i];
      const bool flex = def.width <= 0.0F;
      const float cellW = flex ? flexWidth : def.width;
      const bool isActive = activeSort.has_value() && def.sortField[0] != '\0' &&
          activeSort->first == def.sortField;

      auto cell = ui::row({
          .align = FlexAlign::Center,
          .gap = 2.0F,
          .width = cellW,
          .height = 28.0F,
      });
      Flex* cellRaw = cell.get();
      if (isActive) {
        cellRaw->addChild(ui::glyph({
            .glyph = activeSort->second ? "arrow-down" : "arrow-up",
            .glyphSize = 14.0F,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
        }));
      }
      cellRaw->addChild(ui::label({
          .text = def.title,
          .fontSize = Style::fontSizeBody,
          .fontWeight = FontWeight::Medium,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
          .textAlign = def.rightAlign ? TextAlign::End : TextAlign::Start,
          .flexGrow = 1.0F,
      }));
      if (i + 1 < columns.size()) {
        cellRaw->addChild(ui::box({
            .width = 2.0F,
            .height = 18.0F,
            .configure = [](Box& box) {
              box.setFill(colorSpecFromRole(ColorRole::OutlineVariant));
              box.setRadius(1.0F);
            },
        }));
      }

      auto cellArea = ui::inputArea({
          .acceptedButtons = InputArea::buttonMask(BTN_LEFT),
          .cursorShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
          .hitShape = InputArea::HitShape::Rect,
          .width = cellW,
          .height = 28.0F,
          .configure = [](InputArea& inputArea) { inputArea.setTabStop(false); },
      });
      if (def.sortField[0] != '\0' && onSortClicked) {
        cellArea->setOnClick([onSortClicked, field = std::string(def.sortField)](const InputArea::PointerData&) {
          onSortClicked(field);
        });
      }
      cellArea->addChild(std::move(cell));
      columnsRaw->addChild(std::move(cellArea));
    }

    header->addChild(ui::box({.width = trailingWidth, .height = 36.0F, .configure = clearSpacer}));
    addChild(std::move(header));
    addChild(ui::separator({}));
  }

} // namespace mpdplayer
