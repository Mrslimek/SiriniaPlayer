#pragma once

#include "ui/controls/flex.h"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace mpdplayer {

  // One static table column for ListHeader (and the matching row cells):
  // width 0 = flexible column, fixed widths are logical px.
  struct ListColumnDef {
    const char* title = "";
    float width = 0.0F;
    bool rightAlign = false;
    const char* sortField = ""; // empty = not sortable
  };

  inline constexpr ListColumnDef kAlbumListColumns[] = {
      {"Album", 0.0F, false, "title"},
      {"Artist", 0.0F, false, "artist"},
      {"Year", 64.0F, false, "year"},
      {"Tracks", 80.0F, false, "tracks"},
  };
  inline constexpr ListColumnDef kArtistListColumns[] = {
      {"Artist", 0.0F, false, "name"},
      {"Albums", 80.0F, false, "albums"},
      {"Tracks", 80.0F, false, "tracks"},
  };
  inline constexpr ListColumnDef kPlaylistListColumns[] = {
      {"Playlist", 0.0F, false, "name"},
      {"Tracks", 80.0F, false, "tracks"},
      {"Modified", 170.0F, false, "modified"},
  };

  // Static table header for list views (Luciole-style): label cells with
  // divider pipes, a prefix sort arrow on the active column, click to
  // sort, and a hairline separator underneath. Cell widths are computed
  // with the same row math the list rows use, so labels align over
  // their data at any window width. contentWidth is the list area width
  // (window width minus sidebar and page chrome); trailingWidth reserves
  // the rows' trailing buttons (play/menu) on the right.
  class ListHeader final : public Flex {
  public:
    ListHeader(std::span<const ListColumnDef> columns, float trailingWidth, float contentWidth,
               std::optional<std::pair<std::string, bool>> activeSort,
               std::function<void(const std::string& field)> onSortClicked);
  };

} // namespace mpdplayer
