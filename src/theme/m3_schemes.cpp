#include "theme/fixed_palette.h"
#include "theme/material/color_utils.h"
#include "theme/material/dynamic_scheme.h"
#include "theme/material/hct.h"
#include "theme/material/quantize_wu.h"
#include "theme/palette.h"
#include "theme/palette_generator.h"
#include "theme/scheme.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

// Material Design 3 scheme path. Quantize the resized pixels, score for the
// dominant colourful seed, build a DynamicScheme, then resolve the Material 3
// color roles from it. Seed extraction follows matugen's quantize + score order.

namespace noctalia::theme {

  namespace {

    // ─── Matugen-faithful quant + score ────────────────────────────────
    //
    // Seed extraction follows matugen's pipeline (Rust material_colors crate):
    // wu seeds, then a wsmeans pass whose result keeps cluster index order,
    // then scoring with a stable sort so equal scores keep that order.

    struct ClusterEntry {
      std::uint32_t argb;
      uint32_t population;
    };

    struct DistanceToIndex {
      double distance = 0.0;
      std::size_t index = 0;
      bool operator<(const DistanceToIndex& a) const { return distance < a.distance; }
    };

    // Port of material_colors Rust QuantizerWsmeans::quantize:
    //
    //   • 10 iterations max.
    //   • cluster_indices initialised to i % cluster_count (deterministic).
    //   • Point reassignment is unconditional when a closer cluster exists.
    //   • Termination uses the points_moved count.
    //
    // The final assembly preserves cluster index order (Rust IndexMap
    // insertion order).
    std::vector<ClusterEntry> wsmeansMatugenOrder(
        const std::vector<std::uint32_t>& input_pixels, const std::vector<std::uint32_t>& starting_clusters,
        uint16_t max_colors
    ) {
      if (max_colors == 0 || input_pixels.empty()) {
        return {};
      }
      max_colors = std::min<uint16_t>(max_colors, 256);

      // Dedupe input pixels in insertion order, building parallel
      // points/counts arrays. Matches matugen's IndexMap loop.
      std::unordered_map<std::uint32_t, std::size_t> pixel_to_index;
      std::vector<std::uint32_t> counts;
      std::vector<material::Lab> points;
      counts.reserve(input_pixels.size());
      points.reserve(input_pixels.size());
      for (std::uint32_t pixel : input_pixels) {
        const auto [it, inserted] = pixel_to_index.try_emplace(pixel, counts.size());
        if (inserted) {
          counts.push_back(1);
          points.push_back(material::labFromArgb(pixel));
        } else {
          counts[it->second]++;
        }
      }

      std::size_t cluster_count = std::min(static_cast<std::size_t>(max_colors), points.size());

      std::vector<material::Lab> clusters;
      clusters.reserve(starting_clusters.size());
      for (std::uint32_t argb : starting_clusters) {
        clusters.push_back(material::labFromArgb(argb));
      }
      // matugen relies on Wu returning max_colors entries and would index
      // OOB otherwise. Clamp here so we don't
      // crash on low-cardinality images where Wu returns fewer cubes; the
      // result still matches matugen for the common case.
      if (!starting_clusters.empty()) {
        cluster_count = std::min(cluster_count, starting_clusters.size());
      }

      // Deterministic init, no rand.
      std::vector<std::size_t> cluster_indices;
      cluster_indices.reserve(points.size());
      for (std::size_t i = 0; i < points.size(); i++) {
        cluster_indices.push_back(i % cluster_count);
      }

      std::vector<std::vector<DistanceToIndex>> dmat(cluster_count, std::vector<DistanceToIndex>(cluster_count));
      std::array<std::uint32_t, 256> pixel_count_sums{};

      constexpr std::size_t kMaxIterations = 10;

      for (std::size_t iter = 0; iter < kMaxIterations; iter++) {
        // Build pairwise cluster distance matrix, then sort each row IN
        // PLACE by distance ascending. NB: matugen does the same in-place
        // sort, which has a curious side effect — see the reassign loop.
        for (std::size_t i = 0; i < cluster_count; i++) {
          for (std::size_t j = i + 1; j < cluster_count; j++) {
            double d = clusters[i].deltaE(clusters[j]);
            dmat[j][i] = {d, i};
            dmat[i][j] = {d, j};
          }
        }
        for (std::size_t i = 0; i < cluster_count; i++) {
          std::sort(dmat[i].begin(), dmat[i].end());
        }

        int points_moved = 0;
        for (std::size_t i = 0; i < points.size(); i++) {
          material::Lab point = points[i];
          std::size_t prev_idx = cluster_indices[i];
          double prev_d = point.deltaE(clusters[prev_idx]);
          double min_d = prev_d;
          std::size_t new_idx = cluster_count;
          // Quirk match: matugen's reassign loop reads dmat[prev_idx][j]
          // (the j-th SMALLEST distance from prev_idx, after the in-place
          // sort) but compares against clusters[j] (the j-th cluster by
          // original index). The j on each side refers to a different
          // thing; the early-out cutoff is monotone in j, so the loop ends
          // up only checking the first N clusters (in original order) where
          // N is the count of cluster pairs within 4× of prev_d. We replicate
          // the same indexing for byte-for-byte parity.
          for (std::size_t j = 0; j < cluster_count; j++) {
            if (dmat[prev_idx][j].distance >= 4.0 * prev_d) {
              continue;
            }
            double d = point.deltaE(clusters[j]);
            if (d < min_d) {
              min_d = d;
              new_idx = j;
            }
          }
          if (new_idx != cluster_count) {
            points_moved++;
            cluster_indices[i] = new_idx;
          }
        }
        if (points_moved == 0 && iter > 0) {
          break;
        }

        std::array<double, 256> sa{}, sb{}, sc{};
        for (std::size_t i = 0; i < cluster_count; i++) {
          pixel_count_sums[i] = 0;
        }
        for (std::size_t i = 0; i < points.size(); i++) {
          const std::size_t ci = cluster_indices[i];
          const std::uint32_t cnt = counts[i];
          pixel_count_sums[ci] += cnt;
          sa[ci] += points[i].l * static_cast<double>(cnt);
          sb[ci] += points[i].a * static_cast<double>(cnt);
          sc[ci] += points[i].b * static_cast<double>(cnt);
        }
        for (std::size_t i = 0; i < cluster_count; i++) {
          const std::uint32_t cnt = pixel_count_sums[i];
          if (cnt == 0) {
            clusters[i] = {0, 0, 0};
            continue;
          }
          clusters[i] = {
              sa[i] / static_cast<double>(cnt), sb[i] / static_cast<double>(cnt), sc[i] / static_cast<double>(cnt)
          };
        }
      }

      // Cluster index order, dedupe by argb, drop empties. Matches matugen
      // wsmeans.rs:275-294 exactly (no population sort, no std::map rekey).
      std::vector<ClusterEntry> result;
      for (std::size_t i = 0; i < cluster_count; i++) {
        const std::uint32_t cnt = pixel_count_sums[i];
        if (cnt == 0) {
          continue;
        }
        std::uint32_t argb = material::argbFromLab(clusters[i]);
        bool dup = false;
        for (auto& e : result) {
          if (e.argb == argb) {
            dup = true;
            break;
          }
        }
        if (dup) {
          continue;
        }
        result.push_back({argb, cnt});
      }
      return result;
    }

    // Port of material_colors Rust Score::score (score.rs). Iterates clusters
    // in input order
    // and uses std::stable_sort.
    std::vector<std::uint32_t> scoreMatugen(const std::vector<ClusterEntry>& clusters, int desired, bool filter) {
      constexpr double kTargetChroma = 48.0;
      constexpr double kWeightProportion = 0.7;
      constexpr double kWeightChromaAbove = 0.3;
      constexpr double kWeightChromaBelow = 0.1;
      constexpr double kCutoffChroma = 5.0;
      constexpr double kCutoffExcitedProportion = 0.01;

      std::vector<material::Hct> colors_hct;
      colors_hct.reserve(clusters.size());
      constexpr std::size_t kHueCount = 360;
      std::vector<uint32_t> hue_population(kHueCount, 0);
      double population_sum = 0.0;
      for (const auto& c : clusters) {
        material::Hct hct(c.argb);
        colors_hct.push_back(hct);
        const int hue = material::sanitizeDegreesInt(static_cast<int>(std::floor(hct.hue())));
        hue_population[static_cast<std::size_t>(hue)] += c.population;
        population_sum += c.population;
      }

      std::vector<double> hue_excited(kHueCount, 0.0);
      for (std::size_t hue = 0; hue < kHueCount; hue++) {
        double prop = hue_population[hue] / population_sum;
        const int hueInt = static_cast<int>(hue);
        for (int i = hueInt - 14; i < hueInt + 16; i++) {
          int nh = material::sanitizeDegreesInt(i);
          hue_excited[static_cast<std::size_t>(nh)] += prop;
        }
      }

      struct Scored {
        material::Hct hct;
        double score;
      };
      std::vector<Scored> scored;
      scored.reserve(colors_hct.size());
      for (material::Hct hct : colors_hct) {
        int hue = material::sanitizeDegreesInt(static_cast<int>(std::round(hct.hue())));
        double prop = hue_excited[static_cast<std::size_t>(hue)];
        if (filter && (hct.chroma() < kCutoffChroma || prop <= kCutoffExcitedProportion)) {
          continue;
        }
        double prop_score = prop * 100.0 * kWeightProportion;
        double cw = hct.chroma() < kTargetChroma ? kWeightChromaBelow : kWeightChromaAbove;
        double chroma_score = (hct.chroma() - kTargetChroma) * cw;
        scored.push_back({hct, prop_score + chroma_score});
      }
      // STABLE sort: matches Rust sort_by, preserves cluster insertion order
      // when scores tie.
      std::ranges::stable_sort(scored, std::ranges::greater{}, &Scored::score);

      std::vector<material::Hct> chosen;
      for (int diff = 90; diff >= 15; diff--) {
        chosen.clear();
        for (const auto& e : scored) {
          material::Hct hct = e.hct;
          bool dup = false;
          for (const auto& ch : chosen) {
            if (material::diffDegrees(hct.hue(), ch.hue()) < diff) {
              dup = true;
              break;
            }
          }
          if (!dup) {
            chosen.push_back(hct);
            if (static_cast<int>(chosen.size()) >= desired) {
              break;
            }
          }
        }
        if (static_cast<int>(chosen.size()) >= desired) {
          break;
        }
      }

      std::vector<std::uint32_t> out;
      if (chosen.empty()) {
        out.push_back(0xff4285f4U);
      }
      for (auto& h : chosen) {
        out.push_back(h.argb());
      }
      return out;
    }

    // Build pixels → wu seeds → wsmeans (matugen order) → chroma filter →
    // matugen-style score → first ranked.
    std::uint32_t extractSeed(const std::vector<uint8_t>& rgb112) {
      std::vector<std::uint32_t> pixels;
      pixels.reserve(rgb112.size() / 3);
      for (size_t i = 0; i + 2 < rgb112.size(); i += 3) {
        const uint32_t r = rgb112[i + 0];
        const uint32_t g = rgb112[i + 1];
        const uint32_t b = rgb112[i + 2];
        pixels.push_back(0xff000000U | (r << 16) | (g << 8) | b);
      }

      // Every pixel is opaque: run wu for seeds, then wsmeans.
      auto wu_seeds = material::quantizeWu(pixels, 128);
      auto clusters = wsmeansMatugenOrder(pixels, wu_seeds, 128);

      // Drop low-chroma clusters before scoring (matches matugen's
      // get_source_color_from_image, which calls IndexMap::retain on the
      // quantizer output). This DOES skew the proportions in score, but
      // matugen ships it that way and we need bug-for-bug parity.
      std::erase_if(clusters, [](const ClusterEntry& c) { return material::camFromArgb(c.argb).chroma < 5.0; });

      auto ranked = scoreMatugen(clusters, 4, true);
      return ranked.empty() ? 0xff4285f4U : ranked.front();
    }

    material::Variant toVariant(Scheme scheme) {
      switch (scheme) {
      case Scheme::TonalSpot:
        return material::Variant::TonalSpot;
      case Scheme::Content:
        return material::Variant::Content;
      case Scheme::FruitSalad:
        return material::Variant::FruitSalad;
      case Scheme::Rainbow:
        return material::Variant::Rainbow;
      case Scheme::Monochrome:
        return material::Variant::Monochrome;
      default:
        // Custom schemes are not handled here.
        return material::Variant::TonalSpot;
      }
    }

  } // namespace

  GeneratedPalette generateMaterial(const std::vector<uint8_t>& rgb112, Scheme scheme) {
    const std::uint32_t seed = extractSeed(rgb112);
    const material::Hct source(seed);

    const material::Variant variant = toVariant(scheme);

    GeneratedPalette out;
    out.dark = material::materialTokens(material::makeDynamicScheme(source, variant, true));
    out.light = material::materialTokens(material::makeDynamicScheme(source, variant, false));
    out.dark["source_color"] = seed;
    out.light["source_color"] = seed;
    setGeneratedHoverTokens(out);
    synthesizeTerminalPaletteTokens(out);
    return out;
  }

} // namespace noctalia::theme
