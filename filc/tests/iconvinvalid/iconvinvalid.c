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

int main(void)
{
    test_euc_kr();
    printf("iconv ok\n");
    return 0;
}
