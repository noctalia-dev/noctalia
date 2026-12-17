#include "render/text/pango_caret_map.h"

#include <algorithm>
#include <hb-ot.h>
#include <iterator>

namespace {

  // Glyphs that render one indivisible range of text. Offsets are relative to the run.
  struct Cluster {
    int start = 0;
    int end = 0;
    int startX = 0;
    int endX = 0;
    int firstGlyph = 0;
    int lastGlyph = 0;
  };

  std::vector<Cluster> clustersInReadingOrder(const PangoGlyphString& glyphs, int textLength, bool rtl) {
    std::vector<Cluster> clusters;
    int x = 0;
    for (int i = 0; rtl && i < glyphs.num_glyphs; ++i) {
      x += glyphs.glyphs[i].geometry.width;
    }
    for (int n = 0; n < glyphs.num_glyphs; ++n) {
      const int i = rtl ? glyphs.num_glyphs - 1 - n : n;
      if (clusters.empty() || clusters.back().start != glyphs.log_clusters[i]) {
        if (!clusters.empty()) {
          clusters.back().end = glyphs.log_clusters[i];
        }
        clusters.push_back(
            Cluster{.start = glyphs.log_clusters[i], .end = textLength, .startX = x, .firstGlyph = i, .lastGlyph = i}
        );
      }
      x += rtl ? -glyphs.glyphs[i].geometry.width : glyphs.glyphs[i].geometry.width;
      Cluster& cluster = clusters.back();
      cluster.endX = x;
      cluster.firstGlyph = std::min(cluster.firstGlyph, i);
      cluster.lastGlyph = std::max(cluster.lastGlyph, i);
    }
    return clusters;
  }

  // Places carets inside one cluster: at the font's ligature carets when it has them, else evenly spaced.
  class ClusterCarets {
  public:
    ClusterCarets(const PangoLayoutRun& run, const Cluster& cluster, int count)
        : m_cluster(cluster), m_count(count), m_rtl(run.item->analysis.level % 2 != 0) {
      if (count < 2 || run.item->analysis.font == nullptr) {
        return;
      }
      m_font = pango_font_get_hb_font(run.item->analysis.font);
      // Ligature carets only apply to a cluster with a single glyph that is not a mark.
      const PangoGlyphInfo* base = nullptr;
      for (int i = cluster.firstGlyph; i <= cluster.lastGlyph; ++i) {
        const PangoGlyphInfo& glyph = run.glyphs->glyphs[i];
        if (cluster.firstGlyph != cluster.lastGlyph
            && hb_ot_layout_get_glyph_class(hb_font_get_face(m_font), glyph.glyph) == HB_OT_LAYOUT_GLYPH_CLASS_MARK) {
          continue;
        }
        if (base != nullptr) {
          return;
        }
        base = &glyph;
      }
      m_base = base;
    }

    int xAt(int ordinal) const {
      if (m_count == 0) {
        return m_cluster.startX;
      }
      if (m_base != nullptr && ordinal > 0 && ordinal < m_count) {
        unsigned int found = 1;
        hb_position_t caret = 0;
        const unsigned int total = hb_ot_layout_get_ligature_carets(
            m_font, m_rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR, m_base->glyph, static_cast<unsigned int>(ordinal - 1),
            &found, &caret
        );
        if (total > 0 && found > 0) {
          return (m_rtl ? m_cluster.endX : m_cluster.startX) + caret + m_base->geometry.x_offset;
        }
      }
      // An ellipsis is one cluster standing for all the text it hides, so the products need 64 bits.
      const std::int64_t before = static_cast<std::int64_t>(m_count - ordinal) * m_cluster.startX;
      const std::int64_t after = static_cast<std::int64_t>(ordinal) * m_cluster.endX;
      return static_cast<int>((before + after) / m_count);
    }

  private:
    const Cluster& m_cluster;
    int m_count;
    bool m_rtl;
    hb_font_t* m_font = nullptr;
    const PangoGlyphInfo* m_base = nullptr;
  };

} // namespace

PangoCaretMap::PangoCaretMap(PangoLayout* layout)
    : m_text(pango_layout_get_text(layout)), m_caretAllowed(m_text.size()), m_chars(m_text.size()) {
  int attrCount = 0;
  const PangoLogAttr* attrs = pango_layout_get_log_attrs_readonly(layout, &attrCount);
  const char* p = m_text.data();
  for (int i = 0; i < attrCount && p < m_text.data() + m_text.size(); ++i, p = g_utf8_next_char(p)) {
    m_caretAllowed[static_cast<std::size_t>(p - m_text.data())] = attrs[i].is_cursor_position;
  }

  PangoLayoutIter* iter = pango_layout_get_iter(layout);
  const PangoLayoutLine* current = nullptr;
  do {
    PangoLayoutLine* line = pango_layout_iter_get_line_readonly(iter);
    if (line != current) {
      current = line;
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
    if (const PangoLayoutRun* run = pango_layout_iter_get_run_readonly(iter); run != nullptr) {
      addRun(*run, extents, m_lines.back().runsWidth);
      m_lines.back().runsWidth += pango_glyph_string_get_width(run->glyphs);
    } else {
      m_lines.back().endY = extents.y;
      m_lines.back().endHeight = extents.height;
    }
  } while (pango_layout_iter_next_run(iter));
  pango_layout_iter_free(iter);
}

void PangoCaretMap::addRun(const PangoLayoutRun& run, const PangoRectangle& extents, int runX) {
  const PangoItem& item = *run.item;
  const int runIndex = static_cast<int>(m_runs.size());
  m_runs.push_back(Run{.y = extents.y, .height = extents.height, .level = item.analysis.level});

  const char* text = m_text.data() + item.offset;
  const auto caretAllowed = [&](int offset) {
    return m_caretAllowed[static_cast<std::size_t>(item.offset + offset)] != 0;
  };
  const auto nextChar = [&](int offset) {
    return std::min(item.length, static_cast<int>(g_utf8_next_char(text + offset) - text));
  };

  // Characters that share a grapheme share its edges: the leading edge of its first character and the
  // trailing edge of its last.
  int graphemeStart = 0;
  int leading = runX;
  int trailing = runX;
  const auto closeGrapheme = [&](int end) {
    std::fill(
        m_chars.begin() + item.offset + graphemeStart, m_chars.begin() + item.offset + end,
        Char{.leading = leading, .trailing = trailing, .run = runIndex}
    );
    graphemeStart = end;
  };

  const auto clusters = clustersInReadingOrder(*run.glyphs, item.length, item.analysis.level % 2 != 0);
  for (const Cluster& cluster : clusters) {
    int count = 0;
    for (int offset = cluster.start; offset < cluster.end; offset = nextChar(offset)) {
      count += caretAllowed(offset) ? 1 : 0;
    }
    const ClusterCarets carets(run, cluster, count);
    int ordinal = 0;
    for (int offset = cluster.start; offset < cluster.end; offset = nextChar(offset)) {
      const bool startsGrapheme = caretAllowed(offset);
      if (startsGrapheme) {
        closeGrapheme(offset);
        leading = runX + carets.xAt(ordinal);
      }
      trailing = runX + carets.xAt(std::min(ordinal + 1, count));
      ordinal += startsGrapheme ? 1 : 0;
    }
  }
  closeGrapheme(item.length);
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
  return CharEdges{.leading = line.runsWidth, .trailing = line.runsWidth};
}

int PangoCaretMap::levelAt(int index) const {
  const int run = m_chars[static_cast<std::size_t>(index)].run;
  return run >= 0 ? m_runs[static_cast<std::size_t>(run)].level : 0;
}
