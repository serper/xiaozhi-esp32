// Unit test of spuc::ToSingleLine
// (main/boards/custom/spuc-s3-n16r8-dualmic-st7789/single_line_text.h).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#include "single_line_text.h"

static size_t g_allocs = 0;
void* operator new(size_t n) {
    ++g_allocs;
    void* p = std::malloc(n ? n : 1);
    if (!p)
        std::abort();
    return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

static int g_fail = 0;
static void Expect(const char* in, const char* want, int line) {
    std::string out;
    const char* got = spuc::ToSingleLine(in, out);
    if ((got == nullptr) != (want == nullptr) || (got && std::strcmp(got, want) != 0)) {
        std::fprintf(stderr, "line %d: [%s] -> [%s], want [%s]\n", line, in ? in : "(null)",
                     got ? got : "(null)", want ? want : "(null)");
        ++g_fail;
    }
}
#define EXPECT(in, want) Expect(in, want, __LINE__)

int main() {
    EXPECT(nullptr, nullptr);
    EXPECT("", "");
    EXPECT("Sin saltos, con  dos espacios.", "Sin saltos, con  dos espacios.");
    EXPECT("Uno.\nDos.", "Uno. Dos.");
    EXPECT("Uno.\r\nDos.", "Uno. Dos.");
    EXPECT("Uno.\rDos.", "Uno. Dos.");
    EXPECT("Col\tval", "Col val");
    EXPECT("Uno.\n\nDos.", "Uno. Dos.");                // an empty paragraph is one space
    EXPECT("\n\nUno.\n\n\r\n\nDos.\n\n", "Uno. Dos.");  // none at the start or the end
    EXPECT("Uno. \nDos.", "Uno. Dos.");                 // no double space next to an existing one
    EXPECT("Uno.\n Dos.", "Uno. Dos.");
    EXPECT("\n\r\t", "");
    EXPECT("Mañana\n¿lloverá?\tSí — 中文 😀", "Mañana ¿lloverá? Sí — 中文 😀");  // UTF-8 kept as is
    // Text without breaks: the input pointer itself, no copy.
    {
        const char* plain = "Son las tres.";
        std::string out;
        if (spuc::ToSingleLine(plain, out) != plain || out.capacity() != std::string().capacity()) {
            std::fprintf(stderr, "plain text was copied\n");
            ++g_fail;
        }
    }
    // The input is never modified, and the result is idempotent.
    {
        char buf[] = "A\r\nB\n\nC\tD";
        const std::string copy = buf;
        std::string out, out2;
        const char* r = spuc::ToSingleLine(buf, out);
        if (copy != buf || spuc::ToSingleLine(r, out2) != r) {
            std::fprintf(stderr, "input modified or not idempotent\n");
            ++g_fail;
        }
    }
    // Once the scratch string has held the longest text, no further allocation.
    {
        std::string out, big;
        for (int i = 0; i < 400; ++i)
            big += "palabra\n";
        spuc::ToSingleLine(big.c_str(), out);
        const size_t a0 = g_allocs;
        for (int i = 0; i < 1000; ++i) {
            spuc::ToSingleLine(big.c_str(), out);
            spuc::ToSingleLine("corto\ntexto", out);
        }
        std::printf("allocs after warm-up: %zu\n", g_allocs - a0);
        if (g_allocs != a0)
            ++g_fail;
    }
    if (g_fail) {
        std::fprintf(stderr, "%d failure(s)\n", g_fail);
        return 1;
    }
    std::puts("single line text: all checks passed");
    return 0;
}
