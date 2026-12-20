#include "render/text/pango_caret_map.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>

PangoCaretMap::PangoCaretMap(PangoLayout* layout) : m_text(pango_layout_get_text(layout)), m_chars(m_text.size()) {
  const PangoLogAttr* attrs = pango_layout_get_log_attrs_readonly(layout, nullptr);
  std::vector<int> charIndices(m_text.size() + 1);
  const char* end = m_text.data() + m_text.size();
  int charCount = 0;
  for (const char* p = m_text.data(); p < end; p = g_utf8_next_char(p)) {
    charIndices[static_cast<std::size_t>(p - m_text.data())] = charCount++;
  }

  PangoLayoutIter* iter = pango_layout_get_iter(layout);
  const PangoLayoutLine* current = nullptr;
  int runX = 0;
  do {
    PangoLayoutLine* line = pango_layout_iter_get_line_readonly(iter);
    if (line != current) {
      current = line;
      runX = 0;
      PangoRectangle logical{};
      pango_layout_iter_get_line_extents(iter, nullptr, &logical);
      m_lines.push_back(
          Line{
              .start = line->start_index,
              .end = line->start_index + line->length,
              .x = logical.x,
              .width = logical.width,
              .rtl = pango_layout_line_get_resolved_direction(line) == PANGO_DIRECTION_RTL,
          }
      );
    }

    PangoRectangle extents{};
    pango_layout_iter_get_run_extents(iter, nullptr, &extents);
    // Every line ends with a null run.
    if (PangoLayoutRun* run = pango_layout_iter_get_run_readonly(iter); run != nullptr) {
      addRun(*run, attrs + charIndices[static_cast<std::size_t>(run->item->offset)], extents, runX);
      runX += pango_glyph_string_get_width(run->glyphs);
    } else {
      m_lines.back().endY = extents.y;
      m_lines.back().endHeight = extents.height;
    }
  } while (pango_layout_iter_next_run(iter));
  pango_layout_iter_free(iter);
}

void PangoCaretMap::addRun(PangoLayoutRun& run, const PangoLogAttr* attrs, const PangoRectangle& extents, int runX) {
  PangoItem& item = *run.item;
  const bool rtl = item.analysis.level % 2 != 0;
  const bool ellipsis = (item.analysis.flags & PANGO_ANALYSIS_FLAG_IS_ELLIPSIS) != 0;
  const int runIndex = static_cast<int>(m_runs.size());
  m_runs.push_back(Run{.y = extents.y, .height = extents.height, .level = item.analysis.level});

  // Characters that share a grapheme share its edges: the leading edge of its first character and the
  // trailing edge of its last. The rest of a grapheme that began in an earlier run of the line leads
  // from the run's left edge.
  int clusterStart = rtl ? runX + pango_glyph_string_get_width(run.glyphs) : runX;
  int leading = item.offset == m_lines.back().start ? clusterStart : runX;
  int trailing = leading;
  int graphemeStart = item.offset;
  const auto closeGrapheme = [&](int end) {
    std::fill(
        m_chars.begin() + graphemeStart, m_chars.begin() + end,
        Char{.leading = leading, .trailing = trailing, .run = runIndex}
    );
    graphemeStart = end;
  };

  std::vector<int> logClusters;
  PangoGlyphItemIter cluster{};
  for (gboolean valid = pango_glyph_item_iter_init_start(&cluster, &run, m_text.data()); valid != FALSE;
       valid = pango_glyph_item_iter_next_cluster(&cluster)) {
    const int glyphCount = std::abs(cluster.end_glyph - cluster.start_glyph);
    PangoGlyphInfo* glyphs = run.glyphs->glyphs + (rtl ? cluster.end_glyph + 1 : cluster.start_glyph);
    int width = 0;
    for (int i = 0; i < glyphCount; ++i) {
      width += glyphs[i].geometry.width;
    }
    const auto graphemes =
        std::count_if(attrs + cluster.start_char, attrs + cluster.end_char, [](const PangoLogAttr& attr) {
          return attr.is_cursor_position != 0;
        });

    // Only a ligature needs Pango to place carets between its graphemes. An ellipsis can stand for a
    // whole text, so its carets are spaced here at constant cost each.
    const bool ligature = graphemes > 1 && !ellipsis;
    if (ligature) {
      logClusters.assign(static_cast<std::size_t>(glyphCount), 0);
    }
    const auto edgeAt = [&](int index, int ordinal, bool trailingEdge) {
      if (ligature) {
        PangoGlyphString string{};
        string.num_glyphs = glyphCount;
        string.glyphs = glyphs;
        string.log_clusters = logClusters.data();
        int x = 0;
        pango_glyph_string_index_to_x_full(
            &string, m_text.data() + cluster.start_index, cluster.end_index - cluster.start_index, &item.analysis,
            const_cast<PangoLogAttr*>(attrs + cluster.start_char), index - cluster.start_index,
            trailingEdge ? TRUE : FALSE, &x
        );
        return (rtl ? clusterStart - width : clusterStart) + x;
      }
      if (graphemes == 0) {
        return clusterStart;
      }
      const std::int64_t passed = std::min<std::int64_t>(ordinal + (trailingEdge ? 1 : 0), graphemes);
      return clusterStart + static_cast<int>((rtl ? -width : width) * passed / graphemes);
    };

    int ordinal = 0;
    int index = cluster.start_index;
    for (int i = cluster.start_char; i < cluster.end_char; ++i) {
      const bool startsGrapheme = attrs[i].is_cursor_position != 0;
      if (startsGrapheme) {
        closeGrapheme(index);
        leading = edgeAt(index, ordinal, false);
      }
      trailing = edgeAt(index, ordinal, true);
      ordinal += startsGrapheme ? 1 : 0;
      index = static_cast<int>(g_utf8_next_char(m_text.data() + index) - m_text.data());
    }
    clusterStart += rtl ? -width : width;
  }
  closeGrapheme(item.offset + item.length);
}

PangoCaretMap::Caret PangoCaretMap::caretAt(std::size_t offset) const {
  const int index = clampIndex(offset);
  const Line& line = lineAt(index);
  const int lineLevel = line.rtl ? 1 : 0;

  // The caret sits between two characters, whose facing edges differ where the direction changes.
  int levelBefore = lineLevel;
  int xBefore = line.rtl ? line.width : 0;
  if (index > line.start) {
    const int previous = static_cast<int>(g_utf8_prev_char(m_text.data() + index) - m_text.data());
    levelBefore = levelAt(previous);
    xBefore = lineEdges(line, previous).trailing;
  }
  int levelAfter = lineLevel;
  int xAfter = line.rtl ? 0 : line.width;
  if (index < line.end) {
    levelAfter = levelAt(index);
    xAfter = lineEdges(line, index).leading;
  }

  const bool beforeFollowsLine = levelBefore % 2 == lineLevel;
  const bool afterFollowsLine = levelAfter % 2 == lineLevel;
  const bool attachBefore = beforeFollowsLine && (!afterFollowsLine || levelBefore < levelAfter);

  const int run = index < line.end ? m_chars[static_cast<std::size_t>(index)].run : -1;
  return Caret{
      .x = line.x + (attachBefore ? xBefore : xAfter),
      .y = run >= 0 ? m_runs[static_cast<std::size_t>(run)].y : line.endY,
      .height = run >= 0 ? m_runs[static_cast<std::size_t>(run)].height : line.endHeight,
  };
}

PangoCaretMap::CharEdges PangoCaretMap::charEdgesAt(std::size_t offset) const {
  const int index = clampIndex(offset);
  const Line& line = lineAt(index);
  const CharEdges edges = lineEdges(line, index);
  return CharEdges{.leading = line.x + edges.leading, .trailing = line.x + edges.trailing};
}

int PangoCaretMap::clampIndex(std::size_t index) const { return static_cast<int>(std::min(index, m_text.size())); }

const PangoCaretMap::Line& PangoCaretMap::lineAt(int index) const {
  // A paragraph break belongs to the line before it.
  const auto next = std::ranges::upper_bound(m_lines, index, {}, &Line::start);
  return next == m_lines.begin() ? *next : *std::prev(next);
}

PangoCaretMap::CharEdges PangoCaretMap::lineEdges(const Line& line, int index) const {
  if (index < line.end) {
    const Char& character = m_chars[static_cast<std::size_t>(index)];
    if (character.run >= 0) {
      return CharEdges{.leading = character.leading, .trailing = character.trailing};
    }
  }
  return CharEdges{.leading = line.width, .trailing = line.width};
}

int PangoCaretMap::levelAt(int index) const {
  const int run = m_chars[static_cast<std::size_t>(index)].run;
  return run >= 0 ? m_runs[static_cast<std::size_t>(run)].level : 0;
}
