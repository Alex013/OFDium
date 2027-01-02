#include <ofdium/ofdium.h>

#include <stdio.h>
#include <string.h>

int main(void)
{
    if (ofdium_abi_version() != 1u) {
        fprintf(stderr, "unexpected abi version\n");
        return 1;
    }
    {
        char expected[32];
        snprintf(expected, sizeof(expected), "%u.%u.%u",
                 (unsigned)OFDIUM_VERSION_MAJOR, (unsigned)OFDIUM_VERSION_MINOR, (unsigned)OFDIUM_VERSION_PATCH);
        if (strcmp(expected, "1.0.0") != 0 || strcmp(OFDIUM_VERSION_STRING, expected) != 0 ||
            strcmp(ofdium_version_string(), expected) != 0) {
            fprintf(stderr, "unexpected version string: header=%s macro=%s runtime=%s\n",
                    expected, OFDIUM_VERSION_STRING, ofdium_version_string());
            return 1;
        }
    }
    if (strcmp(ofdium_error_string(OFDIUM_OK), "OK") != 0) {
        fprintf(stderr, "unexpected error string\n");
        return 1;
    }
    ofdium_options opt;
    ofdium_options_init(&opt);
    if (opt.struct_size != sizeof(opt) || opt.mode != OFDIUM_MODE_AUTO) {
        fprintf(stderr, "unexpected defaults\n");
        return 1;
    }
    ofdium_callbacks cb;
    ofdium_callbacks_init(&cb);
    if (cb.struct_size != sizeof(cb) || cb.on_progress != NULL) {
        fprintf(stderr, "unexpected callbacks defaults\n");
        return 1;
    }
    char err[256] = {0};
    const char* input = OFDIUM_TEST_DATA_DIR "/simple.pdf";
    const ofdium_error_code rc = ofdium_convert_file(input, "c_consumer_test.ofd", &opt, NULL, err, sizeof(err));
    if (rc != OFDIUM_OK) {
        fprintf(stderr, "C consumer conversion failed [%s]: %s\n", ofdium_error_string(rc), err);
        return 1;
    }
    FILE* f = fopen("c_consumer_test.ofd", "rb");
    if (f == NULL) {
        fprintf(stderr, "output file missing\n");
        return 1;
    }
    unsigned char head[4] = {0};
    const size_t n = fread(head, 1, sizeof(head), f);
    fclose(f);
    if (n != 4 || head[0] != 'P' || head[1] != 'K' || head[2] != 3 || head[3] != 4) {
        fprintf(stderr, "output is not a ZIP/OFD\n");
        return 1;
    }
    printf("C consumer test passed\n");
    return 0;
}
