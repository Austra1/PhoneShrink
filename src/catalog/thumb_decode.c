/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pipe-only range thumbnail decoder. stdout: "R off len\n" or "F w h bytes\n"+RGB24. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <io.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>

typedef struct { int64_t size, pos; int failed; } Reader;
typedef struct { int turns, mirrored; } Orientation;

static int read_at(void *opaque, uint8_t *buf, int n) {
    Reader *r = opaque;
    if (r->failed) return AVERROR(EIO);
    if (r->pos == r->size) return AVERROR_EOF;
    if (n > 65536) n = 65536;
    if (n > r->size - r->pos) n = (int)(r->size - r->pos);
    if (printf("R %" PRId64 " %d\n", r->pos, n) < 0 || fflush(stdout) || fread(buf, 1, n, stdin) != (size_t)n) {
        r->failed = 1; return AVERROR(EIO);
    }
    r->pos += n; return n;
}
static int64_t seek_to(void *opaque, int64_t off, int whence) {
    Reader *r = opaque;
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) return r->size;
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? r->pos : whence == SEEK_END ? r->size : -1;
    if (base < 0 || off < -base || off > r->size - base) return AVERROR(EINVAL);
    return r->pos = base + off;
}
static int deny_open(AVFormatContext *f, AVIOContext **p, const char *u, int fl, AVDictionary **o) {
    (void)f; (void)p; (void)u; (void)fl; (void)o; return AVERROR(EACCES);
}
static Orientation orientation(const AVFrame *frame, const AVStream *stream) {
    int32_t matrix[9];
    const AVFrameSideData *side = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
    if (side && side->size >= sizeof(matrix)) memcpy(matrix, side->data, sizeof(matrix));
    else {
        const AVCodecParameters *par = stream->codecpar;
        const AVPacketSideData *coded = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
        if (!coded || coded->size < sizeof(matrix)) return (Orientation){0, 0};
        memcpy(matrix, coded->data, sizeof(matrix));
    }
    const double cw = -av_display_rotation_get(matrix);
    const double det = (double)matrix[0] * matrix[4] - (double)matrix[1] * matrix[3];
    if (!isfinite(cw) || det == 0) return (Orientation){0, 0};
    const int turns = (int)round(cw / 90);
    return fabs(cw - 90 * turns) < 0.5 ? (Orientation){(turns + 4) % 4, det < 0} : (Orientation){0, 0};
}
static int emit_frame(const AVFrame *frame, const AVStream *stream) {
    if (frame->width <= 0 || frame->height <= 0) return AVERROR_INVALIDDATA;
    const Orientation o = orientation(frame, stream);
    const int tr = o.turns % 2;
    AVRational sar = frame->sample_aspect_ratio;
    if (sar.num <= 0 || sar.den <= 0) sar = stream->sample_aspect_ratio;
    const double display_w = frame->width * (sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0), display_h = frame->height;
    const double dw = tr ? display_h : display_w, dh = tr ? display_w : display_h;
    const double scale = fmin(1.0, fmin(320 / dw, 180 / dh));
    const int out_w = (int)fmax(1, round(dw * scale)), out_h = (int)fmax(1, round(dh * scale));
    const int w = tr ? out_h : out_w, h = tr ? out_w : out_h;
    struct SwsContext *sws = sws_getContext(frame->width, frame->height, frame->format, w, h, AV_PIX_FMT_RGB24, SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws) return AVERROR(EINVAL);
    uint8_t *planes[4] = {0}; int stride[4] = {0};
    int ret = av_image_alloc(planes, stride, w, h, AV_PIX_FMT_RGB24, 32);
    if (ret >= 0) {
        ret = sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height, planes, stride);
        if (ret != h || printf("F %d %d %d\n", out_w, out_h, out_w * out_h * 3) < 0) ret = AVERROR(EIO);
        else {
            ret = 0; uint8_t row[320 * 3];
            for (int y = 0; y < out_h; ++y) {
                const int ry = o.mirrored && !tr ? out_h - 1 - y : y;
                const uint8_t *line = o.turns ? row : (planes[0] + ry * stride[0]);
                if (o.turns) for (int x = 0; x < out_w; ++x) {
                    const int rx = o.mirrored && tr ? out_w - 1 - x : x;
                    int sx = o.turns == 1 ? ry : o.turns == 2 ? w - 1 - rx : w - 1 - ry;
                    int sy = o.turns == 1 ? h - 1 - rx : o.turns == 2 ? h - 1 - ry : rx;
                    memcpy(row + x * 3, planes[0] + sy * stride[0] + sx * 3, 3);
                }
                if (fwrite(line, 1, (size_t)out_w * 3, stdout) != (size_t)out_w * 3) { ret = AVERROR(EIO); break; }
            }
            if (fflush(stdout)) ret = AVERROR(EIO);
        }
    }
    av_freep(&planes[0]); sws_freeContext(sws); return ret;
}
int main(int argc, char **argv) {
    Reader r = {0, 0, 0}; char *end;
    const int small = (argc == 3) && !strcmp(argv[2], "small");
    const int mp4 = (argc == 3) && !strcmp(argv[2], "mp4");
    const int auto_mode = (argc == 3) && !strcmp(argv[2], "auto");
    if (argc != 3 || (!small && !mp4 && !auto_mode)) return 2;
    errno = 0; r.size = strtoll(argv[1], &end, 10);
    if (errno || *end || r.size <= 0 || _setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
    av_log_set_level(AV_LOG_ERROR);
    const char *step = "allocation";
    AVFormatContext *fmt = avformat_alloc_context();
    AVIOContext *io = NULL; AVCodecContext *dec = NULL; AVDictionary *options = NULL;
    AVPacket *packet = av_packet_alloc(); AVFrame *frame = av_frame_alloc();
    uint8_t *buffer = av_malloc(65536);
    int result = AVERROR(ENOMEM), video = -1;
    if (!fmt || !packet || !frame || !buffer || !(io = avio_alloc_context(buffer, 65536, 0, &r, read_at, NULL, seek_to))) goto done;
    buffer = NULL; fmt->pb = io; fmt->flags |= AVFMT_FLAG_CUSTOM_IO; fmt->io_open = deny_open;
    fmt->max_streams = 32; fmt->max_index_size = 16 * 1024 * 1024; fmt->probesize = 1024 * 1024; fmt->max_analyze_duration = AV_TIME_BASE;
    av_dict_set(&options, "enable_drefs", "0", 0);
    av_dict_set(&options, "format_whitelist", "mov,matroska,webm,avi,mpeg,mpegts,flv,asf,ogg,rm", 0);
    step = "open video";
    if ((result = avformat_open_input(&fmt, NULL, mp4 ? av_find_input_format("mov") : NULL, &options)) < 0) goto done;
    if (!mp4 && (result = avformat_find_stream_info(fmt, NULL)) < 0) goto done;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const AVStream *s = fmt->streams[i];
        if (s->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || (s->disposition & AV_DISPOSITION_ATTACHED_PIC)) continue;
        if (video < 0 || (s->disposition & AV_DISPOSITION_DEFAULT)) video = (int)i;
        if (s->disposition & AV_DISPOSITION_DEFAULT) break;
    }
    step = "select/open video decoder"; result = AVERROR_DECODER_NOT_FOUND;
    if (video < 0) goto done;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) if ((int)i != video) fmt->streams[i]->discard = AVDISCARD_ALL;
    const AVStream *stream = fmt->streams[video]; const AVCodecParameters *par = stream->codecpar;
    const AVCodec *codec = NULL;
    if (par->codec_id == AV_CODEC_ID_AV1) codec = avcodec_find_decoder_by_name("libdav1d");
    if (!codec) codec = avcodec_find_decoder(par->codec_id);
    if (!codec) goto done;
    if (!(dec = avcodec_alloc_context3(codec))) { result = AVERROR(ENOMEM); goto done; }
    if ((result = avcodec_parameters_to_context(dec, par)) < 0) goto done;
    dec->thread_count = 2; dec->thread_type = FF_THREAD_SLICE; dec->max_pixels = 8192LL * 4608;
    if ((result = avcodec_open2(dec, codec, NULL)) < 0) goto done;
    step = "decode first frame";
    for (int video_packets = 0; video_packets < 512 && !r.failed;) {
        int eof = 0;
        result = av_read_frame(fmt, packet);
        if (result == AVERROR_EOF) eof = 1;
        else if (result < 0) goto done;
        else if (packet->stream_index != video) { av_packet_unref(packet); continue; }
        else ++video_packets;
        result = avcodec_send_packet(dec, eof ? NULL : packet);
        if (result == AVERROR_INVALIDDATA && !eof) { av_packet_unref(packet); continue; }
        if (result < 0 && result != AVERROR(EAGAIN)) goto done;
        const int backpressure = result == AVERROR(EAGAIN);
        result = avcodec_receive_frame(dec, frame);
        av_packet_unref(packet);
        if (result == AVERROR(EAGAIN) && !eof && !backpressure) continue;
        if (result < 0) goto done;
        result = r.failed ? AVERROR(EIO) : emit_frame(frame, stream);
        goto done;
    }
    result = AVERROR_INVALIDDATA;
done:
    if (result < 0) { char err[AV_ERROR_MAX_STRING_SIZE]; av_strerror(result, err, sizeof(err)); fprintf(stderr, "%s: %s\n", step, err); }
    av_frame_free(&frame); av_packet_free(&packet); avcodec_free_context(&dec); avformat_close_input(&fmt); av_dict_free(&options);
    if (io) av_freep(&io->buffer);
    avio_context_free(&io); av_free(buffer);
    return result < 0 || r.failed;
}
