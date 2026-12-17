#pragma once

#include <cstddef>
#include <pango/pango.h>
#include <string_view>
#include <vector>

// Caret and character geometry for every byte offset of a layout, collected in one pass over its runs.
//
// Building it is linear in the text and each lookup is cheap. Positions follow the rules of
// pango_layout_get_cursor_pos() and pango_layout_index_to_pos(). The layout must outlive the map.
// All values are in Pango units, in layout coordinates.
class PangoCaretMap {
public:
  struct Caret {
    int x = 0;
    int y = 0;
    int height = 0;
  };

  // Where a character starts and ends in reading order. Right-to-left text has trailing < leading, except
  // for the rest of a grapheme that began in an earlier run of the line: its edges run left to right.
  struct CharEdges {
    int leading = 0;
    int trailing = 0;
  };

  explicit PangoCaretMap(PangoLayout* layout);

  // Strong caret position before the character at `offset`. Offsets past the text clamp to its end.
  Caret caretAt(std::size_t offset) const;
  // Edges of the character at `offset`; both sit at the end of the line for a line break or the text end.
  CharEdges charEdgesAt(std::size_t offset) const;

private:
  struct Line {
    int start = 0;
    int end = 0;
    int x = 0;
    int width = 0;
    bool rtl = false;
    // Vertical extent of positions no run covers, such as the line end.
    int endY = 0;
    int endHeight = 0;
  };

  struct Run {
    int y = 0;
    int height = 0;
    int level = 0;
  };

  // Edges are relative to the line.
  struct Char {
    int leading = 0;
    int trailing = 0;
    int run = -1;
  };

  // `attrs` points at the run's first character.
  void addRun(PangoLayoutRun& run, const PangoLogAttr* attrs, const PangoRectangle& extents, int runX);
  int clampIndex(std::size_t index) const;
  const Line& lineAt(int index) const;
  CharEdges lineEdges(const Line& line, int index) const;
  int levelAt(int index) const;

  std::string_view m_text;
  std::vector<Char> m_chars; // per byte
  std::vector<Line> m_lines;
  std::vector<Run> m_runs;
};
