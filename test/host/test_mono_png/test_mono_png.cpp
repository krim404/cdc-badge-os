// Host unit tests for the strict 1-bit PNG check (checkMonoPng) and its reason
// text (describeMonoPngError), the format of the lock-screen image:
//   - a well-formed file passes, also with ancillary chunks, several IDAT
//     chunks and bytes after IEND
//   - each rule has its own reason: byte limit, signature, size, colour type
//     and bit depth, interlace, transparency, header and chunk structure
//   - every truncation of a good file and absurd declared sizes are refused
//     without reading outside the data
// CRCs and the image data are the decoder's job and are not checked here.
// Run with: pio test -e native

#include <unity.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "../../../components/cdc_image/src/MonoPng.cpp"

using namespace cdc::image;

void setUp(void) {}
void tearDown(void) {}

namespace {

constexpr uint16_t W = 280;
constexpr uint16_t H = 84;
constexpr size_t MAX_BYTES = 8192;

using Bytes = std::vector<uint8_t>;

void putBe32(Bytes& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v >> 24));
    out.push_back(static_cast<uint8_t>(v >> 16));
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}

/** \brief Appends a chunk with a zero CRC (the check leaves CRCs to libpng). */
void putChunk(Bytes& out, const char* type, const Bytes& data) {
    putBe32(out, static_cast<uint32_t>(data.size()));
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    putBe32(out, 0);
}

struct Ihdr {
    uint32_t width = W;
    uint32_t height = H;
    uint8_t depth = 1;
    uint8_t colour = 0;
    uint8_t compression = 0;
    uint8_t filter = 0;
    uint8_t interlace = 0;
};

Bytes ihdrData(const Ihdr& h) {
    Bytes d;
    putBe32(d, h.width);
    putBe32(d, h.height);
    d.insert(d.end(), {h.depth, h.colour, h.compression, h.filter, h.interlace});
    return d;
}

Bytes signature() { return {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'}; }

Bytes buildPng(const Ihdr& h = Ihdr()) {
    Bytes png = signature();
    putChunk(png, "IHDR", ihdrData(h));
    putChunk(png, "IDAT", Bytes(40, 0x55));
    putChunk(png, "IEND", {});
    return png;
}

MonoPngCheck check(const Bytes& png, size_t maxBytes = MAX_BYTES) {
    return checkMonoPng(png.data(), png.size(), W, H, maxBytes);
}

void assertError(MonoPngError expected, const MonoPngCheck& got) {
    TEST_ASSERT_EQUAL_INT(static_cast<int>(expected), static_cast<int>(got.error));
}

std::string describe(const MonoPngCheck& c, const char* name = "lock.png") {
    char out[96];
    describeMonoPngError(c, name, W, H, out, sizeof(out));
    return out;
}

}  // namespace

static void test_good_file_passes(void) {
    const MonoPngCheck c = check(buildPng());
    assertError(MonoPngError::None, c);
    TEST_ASSERT_EQUAL_UINT32(W, c.width);
    TEST_ASSERT_EQUAL_UINT32(H, c.height);
    TEST_ASSERT_EQUAL_STRING("", describe(c).c_str());
}

static void test_ancillary_chunks_split_idat_and_trailing_bytes_pass(void) {
    Bytes png = signature();
    putChunk(png, "IHDR", ihdrData(Ihdr()));
    putChunk(png, "gAMA", Bytes(4, 1));
    putChunk(png, "tEXt", Bytes(30, 'a'));
    putChunk(png, "IDAT", Bytes(10, 1));
    putChunk(png, "IDAT", Bytes(10, 2));
    putChunk(png, "tIME", Bytes(7, 3));
    putChunk(png, "IEND", {});
    png.insert(png.end(), {'j', 'u', 'n', 'k'});
    assertError(MonoPngError::None, check(png));
}

static void test_file_over_the_limit_is_too_large(void) {
    const Bytes png = buildPng();
    assertError(MonoPngError::None, check(png, png.size()));
    const MonoPngCheck c = check(png, png.size() - 1);
    assertError(MonoPngError::TooLarge, c);
    TEST_ASSERT_EQUAL_STRING("lock.png wrong: too large", describe(c).c_str());
}

static void test_missing_signature_is_not_a_png(void) {
    const char gif[] = "GIF89a....";
    const Bytes notPng(gif, gif + sizeof(gif));
    const MonoPngCheck c = check(notPng);
    assertError(MonoPngError::NotPng, c);
    TEST_ASSERT_EQUAL_STRING("lock.png wrong: not a PNG", describe(c).c_str());

    Bytes png = buildPng();
    png[7] = 0x00;
    assertError(MonoPngError::NotPng, check(png));
    assertError(MonoPngError::NotPng, check(Bytes()));
    assertError(MonoPngError::NotPng, checkMonoPng(nullptr, 0, W, H, MAX_BYTES));
}

static void test_wrong_dimensions_name_both_sizes(void) {
    Ihdr h;
    h.width = 100;
    h.height = 40;
    const MonoPngCheck c = check(buildPng(h));
    assertError(MonoPngError::WrongSize, c);
    TEST_ASSERT_EQUAL_STRING("lock.png wrong: size 100x40, need 280x84", describe(c).c_str());

    h = Ihdr();
    h.height = H + 1;
    assertError(MonoPngError::WrongSize, check(buildPng(h)));
    h = Ihdr();
    h.width = 0;
    assertError(MonoPngError::WrongSize, check(buildPng(h)));
}

static void test_huge_declared_sizes_are_wrong_size(void) {
    Ihdr h;
    h.width = 0xFFFFFFFFu;
    h.height = 0x80000000u;
    const MonoPngCheck c = check(buildPng(h));
    assertError(MonoPngError::WrongSize, c);
    TEST_ASSERT_EQUAL_STRING("lock_2.png wrong: size 4294967295x2147483648, need 280x84",
                             describe(c, "lock_2.png").c_str());
    h.width = W + 65536u;  // equal to W in the low 16 bits
    h.height = H;
    assertError(MonoPngError::WrongSize, check(buildPng(h)));
}

static void test_other_colour_type_or_depth_is_not_bilevel(void) {
    const uint8_t cases[][2] = {{8, 0}, {2, 0}, {1, 3}, {8, 2}, {8, 6}, {16, 4}};
    for (const auto& dc : cases) {
        Ihdr h;
        h.depth = dc[0];
        h.colour = dc[1];
        const MonoPngCheck c = check(buildPng(h));
        assertError(MonoPngError::NotBilevel, c);
        TEST_ASSERT_EQUAL_STRING("lock.png wrong: not 1-bit grayscale", describe(c).c_str());
    }
}

static void test_interlaced_is_refused(void) {
    Ihdr h;
    h.interlace = 1;
    const MonoPngCheck c = check(buildPng(h));
    assertError(MonoPngError::Interlaced, c);
    TEST_ASSERT_EQUAL_STRING("lock.png wrong: interlaced", describe(c).c_str());
}

static void test_transparency_chunk_is_refused(void) {
    Bytes png = signature();
    putChunk(png, "IHDR", ihdrData(Ihdr()));
    putChunk(png, "tRNS", Bytes(2, 0));  // gray level 0 (black) transparent
    putChunk(png, "IDAT", Bytes(4, 1));
    putChunk(png, "IEND", {});
    const MonoPngCheck c = check(png);
    assertError(MonoPngError::Transparent, c);
    TEST_ASSERT_EQUAL_STRING("lock.png wrong: has transparency", describe(c).c_str());
}

static void test_bad_header_fields_are_corrupt(void) {
    Ihdr h;
    h.compression = 1;
    const MonoPngCheck c = check(buildPng(h));
    assertError(MonoPngError::Corrupt, c);
    TEST_ASSERT_EQUAL_STRING("lock.png wrong: corrupt", describe(c).c_str());
    h = Ihdr();
    h.filter = 1;
    assertError(MonoPngError::Corrupt, check(buildPng(h)));

    // IHDR not first, or with the wrong length.
    Bytes png = signature();
    putChunk(png, "gAMA", Bytes(4, 1));
    putChunk(png, "IHDR", ihdrData(Ihdr()));
    putChunk(png, "IDAT", Bytes(4, 1));
    putChunk(png, "IEND", {});
    assertError(MonoPngError::Corrupt, check(png));
    png = signature();
    Bytes longIhdr = ihdrData(Ihdr());
    longIhdr.push_back(0);
    putChunk(png, "IHDR", longIhdr);
    putChunk(png, "IDAT", Bytes(4, 1));
    putChunk(png, "IEND", {});
    assertError(MonoPngError::Corrupt, check(png));
}

static void test_broken_chunk_structure_is_corrupt(void) {
    // No IDAT before IEND.
    Bytes png = signature();
    putChunk(png, "IHDR", ihdrData(Ihdr()));
    putChunk(png, "IEND", {});
    assertError(MonoPngError::Corrupt, check(png));

    // IEND with data.
    png = signature();
    putChunk(png, "IHDR", ihdrData(Ihdr()));
    putChunk(png, "IDAT", Bytes(4, 1));
    putChunk(png, "IEND", Bytes(1, 0));
    assertError(MonoPngError::Corrupt, check(png));

    // No IEND at all.
    png = signature();
    putChunk(png, "IHDR", ihdrData(Ihdr()));
    putChunk(png, "IDAT", Bytes(4, 1));
    assertError(MonoPngError::Corrupt, check(png));

    // A chunk length past the end of the file, and one over 2^31 - 1.
    for (uint32_t len : {0x00001000u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu}) {
        png = buildPng();
        const size_t idatLen = 8 + 13 + 12;
        png[idatLen + 0] = static_cast<uint8_t>(len >> 24);
        png[idatLen + 1] = static_cast<uint8_t>(len >> 16);
        png[idatLen + 2] = static_cast<uint8_t>(len >> 8);
        png[idatLen + 3] = static_cast<uint8_t>(len);
        assertError(MonoPngError::Corrupt, check(png));
    }
}

static void test_every_truncation_is_refused(void) {
    const Bytes png = buildPng();
    for (size_t n = 0; n < png.size(); ++n) {
        // A heap copy of exactly n bytes, so a read past the end shows under ASan.
        std::vector<uint8_t> cut(png.begin(), png.begin() + static_cast<long>(n));
        const MonoPngCheck c = checkMonoPng(n ? cut.data() : nullptr, n, W, H, MAX_BYTES);
        TEST_ASSERT_NOT_EQUAL(static_cast<int>(MonoPngError::None), static_cast<int>(c.error));
        const MonoPngError expected = n < 8 ? MonoPngError::NotPng : MonoPngError::Corrupt;
        assertError(expected, c);
    }
}

static void test_describe_truncates_into_small_buffers(void) {
    MonoPngCheck c;
    c.error = MonoPngError::NotBilevel;
    char out[8];
    describeMonoPngError(c, "lock.png", W, H, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("lock.pn", out);
    describeMonoPngError(c, "lock.png", W, H, nullptr, 0);  // no write, no crash
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_good_file_passes);
    RUN_TEST(test_ancillary_chunks_split_idat_and_trailing_bytes_pass);
    RUN_TEST(test_file_over_the_limit_is_too_large);
    RUN_TEST(test_missing_signature_is_not_a_png);
    RUN_TEST(test_wrong_dimensions_name_both_sizes);
    RUN_TEST(test_huge_declared_sizes_are_wrong_size);
    RUN_TEST(test_other_colour_type_or_depth_is_not_bilevel);
    RUN_TEST(test_interlaced_is_refused);
    RUN_TEST(test_transparency_chunk_is_refused);
    RUN_TEST(test_bad_header_fields_are_corrupt);
    RUN_TEST(test_broken_chunk_structure_is_corrupt);
    RUN_TEST(test_every_truncation_is_refused);
    RUN_TEST(test_describe_truncates_into_small_buffers);
    return UNITY_END();
}
