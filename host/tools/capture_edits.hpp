// SPDX-License-Identifier: GPL-3.0-only
// SPDX-FileCopyrightText: 2026 Paul R. Decker

// Timing-step edits applied to an offline capture before reception. Positions
// refer to the original 48 kHz samples. Edits apply in position order, shifting
// later positions; announced gaps use positions in the edited capture.
// Only cuts can be announced: a gap reports missing samples, whereas insertion
// adds samples. Validation precedes mutation; see the result contracts below.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace campaign_tools
{

enum class EditKind : std::uint8_t
{
    cut,           // `frames` removed at `at_frame`
    insert_zeros,  // `frames` of silence inserted at `at_frame`
    insert_repeat, // `frames` inserted at `at_frame`, each a copy of the frame
                   // before it (a duplicated run)
};

struct CaptureEdit
{
    EditKind kind{EditKind::cut};
    std::uint64_t at_frame{};
    std::uint32_t frames{};
    bool announced{};              // cuts only; apply_edits refuses an announced insertion
    std::uint32_t report_frames{}; // with announced: what the capture reports (0
                                   // = the edit's own frames)
};

// A gap the edited capture announces: where, in the edited capture, and what it
// reports.
struct AnnouncedGap
{
    std::uint64_t at_sample{};
    std::uint32_t report_frames{};
};

// The result owns either the parsed edit or its one-line diagnostic; neither
// borrows the argument text. Check the result before reading either alternative.
// `--cut <frame>:<frames>[:announced[=<report_frames>]]`
[[nodiscard]] std::expected<CaptureEdit, std::string> parse_cut(const char* text);
// `--insert <frame>:<frames>[:zeros|repeat]` (zeros is the default; an
// announced field is refused)
[[nodiscard]] std::expected<CaptureEdit, std::string> parse_insert(const char* text);

// Applies the edits to `samples` in place and returns the announced gaps in the
// edited capture's positions. A failed result owns its diagnostic and leaves
// both samples and announced gaps unchanged. An edit outside the capture,
// overlapping edits, or an announced insertion is refused.
[[nodiscard]] std::expected<void, std::string> apply_edits(std::vector<float>& samples, std::span<const CaptureEdit> edits, std::vector<AnnouncedGap>& announced);

} // namespace campaign_tools
