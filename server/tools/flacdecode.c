/*  flacdecode: decodes a Bird Watch clip (mono, 16-bit FLAC) to raw little-endian int16.
 *
 *      flacdecode <in.flac> <out.raw>
 *
 *  Built from the firmware's own libFLAC (components/libflac) by install.sh, so the
 *  server needs no FLAC package. Exit status 0 when the whole stream decoded.       */
#include <stdio.h>
#include <stdint.h>
#include "FLAC/stream_decoder.h"

static FILE *s_out;
static int s_errors;

static FLAC__StreamDecoderWriteStatus on_write(const FLAC__StreamDecoder *d, const FLAC__Frame *frame,
                                               const FLAC__int32 *const buffer[], void *ctx)
{
    (void) d; (void) ctx;
    for (unsigned i = 0; i < frame->header.blocksize; i++) {
        int16_t s = (int16_t) buffer[0][i];         /*  Channel 0: the clips are mono  */
        if (fwrite(&s, sizeof(s), 1, s_out) != 1) {
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
    }
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void on_error(const FLAC__StreamDecoder *d, FLAC__StreamDecoderErrorStatus status, void *ctx)
{
    (void) d; (void) ctx;
    fprintf(stderr, "flacdecode: %s\n", FLAC__StreamDecoderErrorStatusString[status]);
    s_errors++;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: flacdecode <in.flac> <out.raw>\n");
        return 2;
    }
    s_out = fopen(argv[2], "wb");
    if (s_out == NULL) {
        perror(argv[2]);
        return 1;
    }
    FLAC__StreamDecoder *d = FLAC__stream_decoder_new();
    if (d == NULL ||
        FLAC__stream_decoder_init_file(d, argv[1], on_write, NULL, on_error, NULL) != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        fprintf(stderr, "flacdecode: cannot open %s\n", argv[1]);
        return 1;
    }
    int ok = FLAC__stream_decoder_process_until_end_of_stream(d);
    FLAC__stream_decoder_delete(d);
    if (fclose(s_out) != 0) {
        ok = 0;
    }
    return (ok && s_errors == 0) ? 0 : 1;
}
