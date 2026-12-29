#ifndef MP4_FLAC_STREAM_H
#define MP4_FLAC_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../../network/http/stream/http_stream.h"

/* A FLAC stream wrapped in a non-fragmented MP4 file, presented as a seekable
 * native FLAC stream. Zvuk's subscription FLAC URLs are such files: the sample
 * entry carries the STREAMINFO in `dfLa` and the audio frames sit verbatim in
 * `mdat`. Nothing is downloaded up front: the parser reads only box headers
 * and `moov` through the caller's range-capable HTTP stream, then maps reads
 * of the virtual FLAC onto `mdat` payload. The HTTP stream stays caller-owned;
 * this object only remembers spans inside it. */

typedef struct mp4_flac_stream mp4_flac_stream_t;

/* Parses the box structure and builds the FLAC header. Returns NULL when the
 * stream is not seekable, not a non-fragmented MP4 with a `dfLa` STREAMINFO,
 * or has no `mdat` audio. On failure nothing is left allocated. */
mp4_flac_stream_t * mp4_flac_stream_open(http_stream_t * http);

uint64_t mp4_flac_stream_length(const mp4_flac_stream_t * s);
size_t mp4_flac_stream_read(mp4_flac_stream_t * s, void * buf, size_t n);
bool mp4_flac_stream_seek(mp4_flac_stream_t * s, int64_t offset, int origin);
int64_t mp4_flac_stream_tell(const mp4_flac_stream_t * s);

/* Frees the adapter only; `http` remains the caller's to close. */
void mp4_flac_stream_close(mp4_flac_stream_t * s);

#endif
