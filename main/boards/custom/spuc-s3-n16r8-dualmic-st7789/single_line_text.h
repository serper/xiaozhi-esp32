#pragma once
// Text for the single-line subtitle label of the default message style.
//
// LcdDisplay draws subtitles in a bottom bar one text line high, with LV_LABEL_LONG_SCROLL_CIRCULAR
// and a label whose height follows its content. A text with line breaks (answers of the web search
// tool arrive with "\n\n" between paragraphs) makes the label several lines tall; centred in the
// bar, only the bottom of the first line and the top of the third stay visible: scattered fragments
// of letters instead of text. Turning the breaks into spaces keeps the text on one line, where it
// scrolls horizontally as before.
//
// ToSingleLine() returns `in` itself when the text has no '\r', '\n' or '\t' (no copy, the common
// case). Otherwise it writes into `out` and returns out.c_str(): every run of '\r', '\n' and '\t'
// becomes one space (none at the start or the end, none next to an existing space), and every other
// byte is kept as it is, so UTF-8 sequences and the order of the words are untouched (UTF-8 bytes
// of multi-byte characters are all >= 0x80 and never match). `out` keeps its capacity: once it has
// held the longest text, no further allocation happens. The input is never modified.
#include <cstring>
#include <string>

namespace spuc {

inline bool IsLineBreakOrTab(char c) { return c == '\n' || c == '\r' || c == '\t'; }

inline const char* ToSingleLine(const char* in, std::string& out) {
    if (in == nullptr || std::strpbrk(in, "\r\n\t") == nullptr)
        return in;
    out.clear();
    bool pending = false;  // a run of breaks or tabs was skipped
    for (const char* p = in; *p != '\0'; ++p) {
        const char c = *p;
        if (IsLineBreakOrTab(c)) {
            pending = true;
            continue;
        }
        if (pending && !out.empty() && out.back() != ' ' && c != ' ')
            out.push_back(' ');
        pending = false;
        out.push_back(c);
    }
    return out.c_str();
}

}  // namespace spuc
