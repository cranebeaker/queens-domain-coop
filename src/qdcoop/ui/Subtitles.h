// Knights' Domain: lines of text at the bottom centre of the screen in the game's own dialogue font (the font the
// Grave Guardian and the other characters speak in), drawn with the game's UMG widgets. Text chat uses it.
#pragma once
#include <string>
#include <vector>

namespace qd::ui {

struct SubtitleLine {
    std::string who;      // UTF-8, drawn in gold before the text; empty: the text alone
    std::string text;     // UTF-8
    float alpha = 1.0f;   // fade
    bool dim = false;     // greyed (a hint, not something said)
};

// Game thread. Shows `lines` oldest first, the newest at the bottom; an empty list hides them. Returns false while the
// game's font is not there (title screen, or not loaded yet): the caller draws the lines another way.
bool ShowSubtitles(const std::vector<SubtitleLine>& lines);
void ShutdownSubtitles();   // game thread
std::string DescribeSubtitles();   // game thread: what is on the screen (dev command `party subs`)

}  // namespace qd::ui
