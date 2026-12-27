/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / WMA Pro, Lossless and Voice decoder filter.
 *
 *  The decoders are those of FFmpeg's libavcodec, built alone. A demultiplexer
 *  (asfdmx) gives the WAVEFORMATEX of the stream as decoder configuration. WMA
 *  versions 1 and 2, the usual ones, are read by a smaller filter, libwma.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/log.h>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

#define MAX_CHANNELS 8

typedef struct
{
	GF_FilterPid *ipid, *opid;
	AVCodecContext *dec;
	AVPacket *pkt;
	AVFrame *frame;
	u32 timescale;
	u32 rate, channels;
	u64 mask;
	Bool started, flushed;
	u64 first, sent; /* time of the first packet, samples sent since */
	u32 nb_bad;
} GF_WMAProDecCtx;

static u64 gpac_layout(const AVChannelLayout *l)
{
	static const struct { u64 av, gf; } map[] = {
		{AV_CH_FRONT_LEFT, GF_AUDIO_CH_FRONT_LEFT},
		{AV_CH_FRONT_RIGHT, GF_AUDIO_CH_FRONT_RIGHT},
		{AV_CH_FRONT_CENTER, GF_AUDIO_CH_FRONT_CENTER},
		{AV_CH_LOW_FREQUENCY, GF_AUDIO_CH_LFE},
		{AV_CH_SIDE_LEFT, GF_AUDIO_CH_SURROUND_LEFT},
		{AV_CH_SIDE_RIGHT, GF_AUDIO_CH_SURROUND_RIGHT},
		{AV_CH_BACK_LEFT, GF_AUDIO_CH_REAR_SURROUND_LEFT},
		{AV_CH_BACK_RIGHT, GF_AUDIO_CH_REAR_SURROUND_RIGHT},
		{AV_CH_BACK_CENTER, GF_AUDIO_CH_REAR_CENTER},
		{AV_CH_FRONT_LEFT_OF_CENTER, GF_AUDIO_CH_FRONT_CENTER_LEFT},
		{AV_CH_FRONT_RIGHT_OF_CENTER, GF_AUDIO_CH_FRONT_CENTER_RIGHT},
		{AV_CH_SURROUND_DIRECT_LEFT, GF_AUDIO_CH_SURROUND_DIRECT_LEFT},
		{AV_CH_SURROUND_DIRECT_RIGHT, GF_AUDIO_CH_SURROUND_DIRECT_RIGHT},
		{AV_CH_WIDE_LEFT, GF_AUDIO_CH_WIDE_FRONT_LEFT},
		{AV_CH_WIDE_RIGHT, GF_AUDIO_CH_WIDE_FRONT_RIGHT},
		{AV_CH_TOP_FRONT_LEFT, GF_AUDIO_CH_FRONT_TOP_LEFT},
		{AV_CH_TOP_FRONT_RIGHT, GF_AUDIO_CH_FRONT_TOP_RIGHT},
		{AV_CH_TOP_FRONT_CENTER, GF_AUDIO_CH_FRONT_TOP_CENTER},
		{AV_CH_TOP_CENTER, GF_AUDIO_CH_CENTER_SURROUND_TOP},
		{AV_CH_LOW_FREQUENCY_2, GF_AUDIO_CH_LFE2},
	};
	u32 i;
	u64 out = 0;
	for (i = 0; i < GF_ARRAY_LENGTH(map); i++)
		if (l->u.mask & map[i].av)
			out |= map[i].gf;
	return out;
}

static u32 rd16(const u8 *p) { return p[0] | p[1] << 8; }
static u32 rd32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

static enum AVCodecID codec_of(u32 codec)
{
	switch (codec)
	{
	case GF_4CC('W', 'M', 'A', 'P'): return AV_CODEC_ID_WMAPRO;
	case GF_4CC('W', 'M', 'A', 'L'): return AV_CODEC_ID_WMALOSSLESS;
	case GF_4CC('W', 'M', 'A', 'V'): return AV_CODEC_ID_WMAVOICE;
	default: return AV_CODEC_ID_NONE;
	}
}

static GF_Err open_decoder(GF_WMAProDecCtx *ctx, enum AVCodecID id, const u8 *wfx, u32 size)
{
	const AVCodec *codec = avcodec_find_decoder(id);
	u32 extra;
	avcodec_free_context(&ctx->dec);
	if (!codec || (size < 18)) return GF_NOT_SUPPORTED;
	ctx->dec = avcodec_alloc_context3(codec);
	if (!ctx->dec) return GF_OUT_OF_MEM;
	extra = rd16(wfx + 16);
	if (extra > size - 18) extra = size - 18;
	ctx->dec->thread_count = 1;
	av_channel_layout_default(&ctx->dec->ch_layout, (int)rd16(wfx + 2));
	ctx->dec->sample_rate = (int)rd32(wfx + 4);
	ctx->dec->bit_rate = (int64_t)rd32(wfx + 8) * 8;
	ctx->dec->block_align = (int)rd16(wfx + 12);
	ctx->dec->bits_per_coded_sample = (int)rd16(wfx + 14);
	ctx->dec->extradata = av_mallocz(extra + AV_INPUT_BUFFER_PADDING_SIZE);
	if (!ctx->dec->extradata) return GF_OUT_OF_MEM;
	memcpy(ctx->dec->extradata, wfx + 18, extra);
	ctx->dec->extradata_size = (int)extra;
	if ((ctx->dec->sample_rate <= 0) || (avcodec_open2(ctx->dec, codec, NULL) < 0))
	{
		avcodec_free_context(&ctx->dec);
		return GF_NON_COMPLIANT_BITSTREAM;
	}
	return GF_OK;
}

static void set_format(GF_WMAProDecCtx *ctx, u32 rate, u32 channels, u64 mask)
{
	if ((rate == ctx->rate) && (channels == ctx->channels) && (mask == ctx->mask)) return;
	/* the times are counted in samples */
	if (ctx->rate && (rate != ctx->rate))
	{
		ctx->first = gf_timestamp_rescale(ctx->first + ctx->sent, ctx->rate, rate);
		ctx->sent = 0;
	}
	ctx->rate = rate;
	ctx->channels = channels;
	ctx->mask = mask;
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_SAMPLE_RATE, &PROP_UINT(rate));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(rate));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_NUM_CHANNELS, &PROP_UINT(channels));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CHANNEL_LAYOUT, &PROP_LONGUINT(mask));
}

static u64 layout_of(const AVChannelLayout *l)
{
	return (l->order == AV_CHANNEL_ORDER_NATIVE) ? gpac_layout(l) : 0;
}

static GF_Err wmaprodec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_WMAProDecCtx *ctx = (GF_WMAProDecCtx *)gf_filter_get_udta(filter);
	const GF_PropertyValue *p, *c;
	GF_Err e;

	if (is_remove)
	{
		if (ctx->opid) gf_filter_pid_remove(ctx->opid);
		ctx->opid = ctx->ipid = NULL;
		avcodec_free_context(&ctx->dec);
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid)) return GF_NOT_SUPPORTED;
	c = gf_filter_pid_get_property(pid, GF_PROP_PID_CODECID);
	p = gf_filter_pid_get_property(pid, GF_PROP_PID_DECODER_CONFIG);
	if (!c || !p || !p->value.data.ptr) return GF_NOT_SUPPORTED;
	e = open_decoder(ctx, codec_of(c->value.uint), p->value.data.ptr, p->value.data.size);
	if (e) return e;
	if ((ctx->dec->ch_layout.nb_channels < 1) || (ctx->dec->ch_layout.nb_channels > MAX_CHANNELS)) return GF_NOT_SUPPORTED;
	p = gf_filter_pid_get_property(pid, GF_PROP_PID_TIMESCALE);
	ctx->timescale = (p && p->value.uint) ? p->value.uint : 1000;
	ctx->ipid = pid;
	ctx->started = ctx->flushed = GF_FALSE;
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);

	if (!ctx->opid) ctx->opid = gf_filter_pid_new(filter);
	if (!ctx->opid) return GF_OUT_OF_MEM;
	gf_filter_pid_copy_properties(ctx->opid, pid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_UNFRAMED, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_BITRATE, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_AUDIO));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_AUDIO_FORMAT, &PROP_UINT(GF_AUDIO_FMT_S16));
	ctx->rate = 0;
	set_format(ctx, (u32)ctx->dec->sample_rate, (u32)ctx->dec->ch_layout.nb_channels, layout_of(&ctx->dec->ch_layout));
	return GF_OK;
}

static s16 from_float(float v)
{
	v *= 32768.0f;
	if (!(v > -32768.0f)) return -32768;
	if (v >= 32767.0f) return 32767;
	return (s16)((v < 0) ? (v - 0.5f) : (v + 0.5f));
}

static GF_Err send_frame(GF_WMAProDecCtx *ctx)
{
	const AVFrame *f = ctx->frame;
	const u32 n = (u32)f->nb_samples, nch = (u32)f->ch_layout.nb_channels;
	GF_FilterPacket *pck;
	u8 *data;
	s16 *out;
	u32 i, c;

	if (!n || !nch || (nch > MAX_CHANNELS) || (f->sample_rate <= 0)) return GF_OK;
	set_format(ctx, (u32)f->sample_rate, nch, layout_of(&f->ch_layout));
	pck = gf_filter_pck_new_alloc(ctx->opid, n * nch * 2, &data);
	if (!pck) return GF_OUT_OF_MEM;
	out = (s16 *)data;
	for (c = 0; c < nch; c++)
	{
		const u8 *in = f->extended_data[av_sample_fmt_is_planar(f->format) ? c : 0];
		const u32 step = av_sample_fmt_is_planar(f->format) ? 1 : nch, at = (step == 1) ? 0 : c;
		switch (av_get_packed_sample_fmt(f->format))
		{
		case AV_SAMPLE_FMT_FLT:
			for (i = 0; i < n; i++) out[i * nch + c] = from_float(((const float *)in)[i * step + at]);
			break;
		case AV_SAMPLE_FMT_S16:
			for (i = 0; i < n; i++) out[i * nch + c] = ((const s16 *)in)[i * step + at];
			break;
		case AV_SAMPLE_FMT_S32:
			for (i = 0; i < n; i++) out[i * nch + c] = (s16)(((const s32 *)in)[i * step + at] >> 16);
			break;
		default:
			memset(data, 0, n * nch * 2);
		}
	}
	gf_filter_pck_set_cts(pck, ctx->first + ctx->sent);
	gf_filter_pck_set_duration(pck, n);
	gf_filter_pck_set_sap(pck, GF_FILTER_SAP_1);
	ctx->sent += n;
	return gf_filter_pck_send(pck);
}

static GF_Err receive_frames(GF_WMAProDecCtx *ctx)
{
	GF_Err e = GF_OK;
	int r;
	while (!e && ((r = avcodec_receive_frame(ctx->dec, ctx->frame)) != AVERROR(EAGAIN)) && (r != AVERROR_EOF))
	{
		if (r < 0)
		{
			ctx->nb_bad++;
			/* the rest of the packet is given up */
			break;
		}
		e = send_frame(ctx);
		av_frame_unref(ctx->frame);
	}
	return e;
}

static GF_Err wmaprodec_process(GF_Filter *filter)
{
	GF_WMAProDecCtx *ctx = (GF_WMAProDecCtx *)gf_filter_get_udta(filter);
	GF_FilterPacket *pck;
	const u8 *data;
	u32 size;

	if (!ctx->ipid || !ctx->dec) return GF_OK;
	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (!gf_filter_pid_is_eos(ctx->ipid)) return GF_OK;
		if (!ctx->flushed)
		{
			avcodec_send_packet(ctx->dec, NULL);
			receive_frames(ctx);
			avcodec_flush_buffers(ctx->dec);
			if (ctx->nb_bad)
				GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[WMAProDec] %u damaged packets\n", ctx->nb_bad));
			ctx->nb_bad = 0;
			ctx->started = GF_FALSE;
		}
		ctx->flushed = GF_TRUE;
		gf_filter_pid_set_eos(ctx->opid);
		return GF_EOS;
	}
	ctx->flushed = GF_FALSE;
	data = gf_filter_pck_get_data(pck, &size);
	if (!data || !size)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OK;
	}
	if (!ctx->started)
	{
		const u64 cts = gf_filter_pck_get_cts(pck);
		ctx->started = GF_TRUE;
		ctx->first = (cts == GF_FILTER_NO_TS) ? 0 : gf_timestamp_rescale(cts, ctx->timescale, ctx->rate);
		ctx->sent = 0;
	}
	if (av_new_packet(ctx->pkt, (int)size) < 0) return GF_OUT_OF_MEM;
	memcpy(ctx->pkt->data, data, size);
	gf_filter_pid_drop_packet(ctx->ipid);
	if (avcodec_send_packet(ctx->dec, ctx->pkt) < 0) ctx->nb_bad++;
	av_packet_unref(ctx->pkt);
	return receive_frames(ctx);
}

static GF_Err wmaprodec_initialize(GF_Filter *filter)
{
	GF_WMAProDecCtx *ctx = (GF_WMAProDecCtx *)gf_filter_get_udta(filter);
	av_log_set_level(AV_LOG_QUIET);
	ctx->pkt = av_packet_alloc();
	ctx->frame = av_frame_alloc();
	return (ctx->pkt && ctx->frame) ? GF_OK : GF_OUT_OF_MEM;
}

static void wmaprodec_finalize(GF_Filter *filter)
{
	GF_WMAProDecCtx *ctx = (GF_WMAProDecCtx *)gf_filter_get_udta(filter);
	avcodec_free_context(&ctx->dec);
	av_packet_free(&ctx->pkt);
	av_frame_free(&ctx->frame);
}

static const GF_FilterCapability WMAProDecCaps[] = {
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', 'P')),
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', 'L')),
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_4CC('W', 'M', 'A', 'V')),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister WMAProDecRegister = {
	.name = "wmaprodec",
	GF_FS_SET_DESCRIPTION("WMA Pro, Lossless and Voice decoder")
	GF_FS_SET_HELP("This filter decodes Windows Media Audio Professional, Lossless and Voice with the decoders of FFmpeg.")
	.private_size = sizeof(GF_WMAProDecCtx),
	SETCAPS(WMAProDecCaps),
	.initialize = wmaprodec_initialize,
	.finalize = wmaprodec_finalize,
	.configure_pid = wmaprodec_configure_pid,
	.process = wmaprodec_process,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE wmaprodec_register(GF_FilterSession *session)
{
	return &WMAProDecRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_wmaprodec(void) {
	gf_filter_auto_register("wmaprodec", wmaprodec_register);
}
