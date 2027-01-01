#include <errno.h>
#include <iconv.h>
#include <stdfil.h>
#include <stdio.h>
#include <string.h>

/* Returns the number of bytes in the output, or -1. */
static int convert(iconv_t cd, const char* input, size_t input_size, char* output, size_t output_size)
{
    char* in = (char*)input;
    char* out = output;
    size_t in_left = input_size;
    size_t out_left = output_size;
    size_t result;

    iconv(cd, NULL, NULL, NULL, NULL);
    errno = 0;
    result = iconv(cd, &in, &in_left, &out, &out_left);
    ZASSERT(out >= output);
    ZASSERT(out <= output + output_size);
    ZASSERT((size_t)(out - output) == output_size - out_left);
    if (result == (size_t)-1) {
        ZASSERT(errno == EILSEQ || errno == EINVAL);
        return -1;
    }
    ZASSERT(!in_left);
    return out - output;
}

/* All pairs of bytes, including those that EUC-KR does not define. */
static void test_euc_kr(void)
{
    char input[2];
    char output[8];
    int num_valid = 0;
    iconv_t cd = iconv_open("UTF-8", "EUC-KR");
    if (cd == (iconv_t)-1)
        return;

    for (int first = 0x80; first < 0x100; ++first) {
        for (int second = 0; second < 0x100; ++second) {
            input[0] = first;
            input[1] = second;
            if (convert(cd, input, sizeof(input), output, sizeof(output)) > 0)
                num_valid++;
        }
    }
    ZASSERT(num_valid >= 8000);

    ZASSERT(convert(cd, "\xb0\xa1", 2, output, sizeof(output)) == 3);
    ZASSERT(!memcmp(output, "\xea\xb0\x80", 3));
    ZASSERT(convert(cd, "\xc8\x41", 2, output, sizeof(output)) == -1);
    ZASSERT(!iconv_close(cd));
}

struct character {
    const char* gb18030;
    const char* utf8;
};

/* Characters with four bytes, before and after the surrogates and outside the BMP. */
static const struct character characters[] = {
    { "\x81\x30\x81\x30", "\xc2\x80" },
    { "\x81\x30\xd1\x33", "\xcf\xbf" },
    { "\x81\x36\xa3\x35", "\xe1\xbf\xbf" },
    { "\x82\x35\x8f\x33", "\xe9\xbe\xa6" },
    { "\x83\x36\xc7\x38", "\xed\x9f\xbf" },
    { "\x84\x30\xb2\x32", "\xef\xac\x80" },
    { "\x84\x31\xa4\x39", "\xef\xbf\xbf" },
    { "\x90\x30\x81\x30", "\xf0\x90\x80\x80" },
    { "\x94\x39\xfc\x36", "\xf0\x9f\x98\x80" },
    { "\xe3\x32\x9a\x35", "\xf4\x8f\xbf\xbf" },
};

static void test_gb18030(void)
{
    char output[8];
    iconv_t cd = iconv_open("UTF-8", "GB18030");
    if (cd == (iconv_t)-1)
        return;

    for (int round = 0; round < 1000; ++round) {
        for (size_t i = 0; i < sizeof(characters) / sizeof(characters[0]); ++i) {
            size_t size = strlen(characters[i].utf8);
            ZASSERT(convert(cd, characters[i].gb18030, 4, output, sizeof(output)) == (int)size);
            ZASSERT(!memcmp(output, characters[i].utf8, size));
        }
    }
    ZASSERT(!iconv_close(cd));
}

int main(void)
{
    test_euc_kr();
    test_gb18030();
    printf("iconv ok\n");
    return 0;
}
