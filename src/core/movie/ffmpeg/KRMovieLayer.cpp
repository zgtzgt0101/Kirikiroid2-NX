#include "KRMovieLayer.h"
#include "VideoCodec.h"
#include "LayerBitmapIntf.h"
#include "Application.h"
#include "VideoOvlImpl.h"
#include <chrono>
extern "C" {
#include "libswscale/swscale.h"
}
#ifdef __SWITCH__
extern "C" void K2SDiagLog(const char *fmt, ...);
#endif

NS_KRMOVIE_BEGIN

#ifdef __SWITCH__
// [K2S V5] layer-mode RGBA upload (copy into tTVPBaseTexture) stats
static unsigned g_k2sLayerUploads = 0;
static unsigned long long g_k2sLayerUploadTotalUs = 0;
static long long g_k2sLayerUploadMaxUs = 0;
static unsigned g_k2sLayerUploadSlow = 0;
static unsigned g_k2sLayerUploadFails = 0;
#endif

VideoPresentLayer::~VideoPresentLayer()
{
	TVPRemoveContinuousEventHook(this);
}

tTVPBaseTexture* VideoPresentLayer::GetFrontBuffer()
{
	BitmapPicture pic;
	if (!m_usedPicture) {
		return nullptr;
	}
	{
		std::lock_guard<std::mutex> lk(m_mtxPicture);
		BitmapPicture &picbuf = m_picture[m_curPicture];
		picbuf.swap(pic);
		m_curPicture = (m_curPicture + 1) & (MAX_BUFFER_COUNT - 1);
		--m_usedPicture;
		assert(m_usedPicture >= 0);
		m_condPicture.notify_all();
	}
	FrameMove();
	int n = m_nCurBmpBuff;
	m_nCurBmpBuff = !m_nCurBmpBuff;
	bool k2sUpdOk = (m_BmpBits[n] != nullptr && pic.data[0] != nullptr);
#ifdef __SWITCH__
	auto k2sT0 = std::chrono::steady_clock::now();
#endif
	if (k2sUpdOk) {
		m_BmpBits[n]->Update(pic.data[0], pic.width * 4, 0, 0, pic.width, pic.height);
		// [K2S P1] The copy into the software texture above is synchronous; return the
		// RGBA buffer to the exact-resolution pool instead of freeing/reallocating per frame.
		ReleaseRGBAFrameBuffer(pic.data[0], pic.width, pic.height);
		pic.data[0] = nullptr;
	}
#ifdef __SWITCH__
	long long k2sUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - k2sT0).count();
	if (k2sUpdOk) {
		++g_k2sLayerUploads;
		g_k2sLayerUploadTotalUs += (unsigned long long)k2sUs;
		if (k2sUs > g_k2sLayerUploadMaxUs) g_k2sLayerUploadMaxUs = k2sUs;
		if (k2sUs >= 6000 && g_k2sLayerUploadSlow < 80) {
			++g_k2sLayerUploadSlow;
			K2SDiagLog("KV5 layer upload slow W=%d H=%d us=%lld n=%u", pic.width, pic.height, k2sUs, g_k2sLayerUploads);
		}
		if ((g_k2sLayerUploads % 120) == 0) {
			K2SDiagLog("KV5 layer upload W=%d H=%d avgUs=%llu maxUs=%lld n=%u slow=%u",
				pic.width, pic.height, g_k2sLayerUploadTotalUs / g_k2sLayerUploads,
				g_k2sLayerUploadMaxUs, g_k2sLayerUploads, g_k2sLayerUploadSlow);
		}
	} else {
		++g_k2sLayerUploadFails;
		if (g_k2sLayerUploadFails <= 20)
			K2SDiagLog("KV5 layer upload FAIL W=%d H=%d bmp=%d data=%d", pic.width, pic.height,
				m_BmpBits[n] != nullptr ? 1 : 0, pic.data[0] != nullptr ? 1 : 0);
	}
#endif
	return m_BmpBits[n];
}

void VideoPresentLayer::SetVideoBuffer(tTVPBaseTexture *buff1, tTVPBaseTexture *buff2, long size)
{
	m_BmpBits[0] = buff1;
	m_BmpBits[1] = buff2;
	m_nCurBmpBuff = 0;
//	TVPAddContinuousEventHook(this);
}

void VideoPresentLayer::OnContinuousCallback(tjs_uint64 tick)
{
	if (!m_usedPicture) return;
	double m_curpts = m_pPlayer->GetClock() / DVD_TIME_BASE;
	{
		std::lock_guard<std::mutex> lk(m_mtxPicture);
		BitmapPicture &picbuf = m_picture[m_curPicture];
		// check pts
		if (picbuf.pts > m_curpts) { // present in future
			return;
		}
	}
#if 0
	do { // skip frame
		pic.Clear();
		picbuf.swap(pic);
		m_curPicture = (m_curPicture + 1) & (MAX_BUFFER_COUNT - 1);
		--m_usedPicture;
	} while (m_usedPicture > 0 && m_curpts >= m_picture[m_curPicture].pts);
	assert(m_usedPicture >= 0);
#endif
	OnPlayEvent(KRMovieEvent::Update, nullptr);
}

int VideoPresentLayer::AddVideoPicture(DVDVideoPicture &pic, int index)
{
	// from other thread
	if (pic.format != RENDER_FMT_YUV420P) return -2;
	if (pic.pts == DVD_NOPTS_VALUE) return 0;

	if (m_usedPicture >= MAX_BUFFER_COUNT) {
		std::unique_lock<std::mutex> lk(m_mtxPicture);
		m_condPicture.wait(lk);
	}
	if (m_usedPicture >= MAX_BUFFER_COUNT) return -1;

	int width = pic.iWidth, height = pic.iHeight;
	if (width <= 0 || height <= 0) return -1;

#ifdef __SWITCH__
	bool k2sDiagFirst = (width != m_diagLastW || height != m_diagLastH);
	if (k2sDiagFirst) {
		K2SDiagLog("KV5 vid decode out mode=layer W=%d H=%d fmt=%d lines=%d/%d/%d",
			width, height, (int)pic.format, pic.iLineSize[0], pic.iLineSize[1], pic.iLineSize[2]);
		m_diagLastW = width; m_diagLastH = height;
	}
#endif

	// [K2S P1] Reuse an exact-size RGBA buffer from this overlay's pool instead of
	// allocating/freeing a multi-MB block for every frame. AcquireRGBAFrameBuffer only
	// returns an entry with exactly matching width/height; other sizes are freed.
	uint8_t *data = AcquireRGBAFrameBuffer(width, height);
	if (!data) return -1;
	int datasize = width * 4;

	img_convert_ctx = sws_getCachedContext(
		img_convert_ctx, width, height, AV_PIX_FMT_YUV420P, width, height,
		AV_PIX_FMT_RGBA, /*sws_flags*/SWS_FAST_BILINEAR, NULL, NULL, NULL);
	if (!img_convert_ctx) {
		ReleaseRGBAFrameBuffer(data, width, height);
#ifdef __SWITCH__
		static unsigned k2sCtxFailLogged = 0;
		if (k2sCtxFailLogged < 40) {
			++k2sCtxFailLogged;
			K2SDiagLog("KV5 yuv2rgba FAIL W=%d H=%d reason=sws_ctx_null n=%u", width, height, k2sCtxFailLogged);
		}
#endif
		return -1;
	}
	int processed = sws_scale(img_convert_ctx, pic.data, pic.iLineSize, 0, pic.iHeight, &data, &datasize);
	// [K2S V6a] Accept both success conventions: generic/x86 sws_scale() returns
	// the converted height, while FFmpeg 3.2.19's aarch64 NEON unscaled
	// YUV420P->RGBA wrapper returns 0 on success. Still reject negative error
	// codes and partial/non-full results so real conversion failures fail.
	if (processed != height && processed != 0) {
		// Do not enqueue a partially converted / failed frame.
		ReleaseRGBAFrameBuffer(data, width, height);
#ifdef __SWITCH__
		static unsigned k2sSwsFailLogged = 0;
		if (k2sSwsFailLogged < 40) {
			++k2sSwsFailLogged;
			K2SDiagLog("KV5 yuv2rgba FAIL W=%d H=%d reason=sws_ret swsRet=%d n=%u", width, height, processed, k2sSwsFailLogged);
		}
#endif
		return -1;
	}
#ifdef __SWITCH__
	if (k2sDiagFirst) {
		// [K2S V5] YUV->RGBA conversion result for the first frame of this resolution:
		// cheap sample checksum + channel means (sample every 4th pixel) to catch all-black/
		// all-white/blank frames and detect wrong strides or color conversion.
		const size_t k2sPixels = (size_t)width * (size_t)height;
		unsigned long long k2sSr = 0, k2sSg = 0, k2sSb = 0, k2sSa = 0, k2sHash = 14695981039346656037ULL;
		size_t k2sSamp = 0;
		for (size_t i = 0; i < k2sPixels; i += 4) {
			const uint8_t *p = data + i * 4;
			k2sSr += p[0]; k2sSg += p[1]; k2sSb += p[2]; k2sSa += p[3];
			k2sHash = (k2sHash ^ (unsigned long long)p[0]) * 1099511628211ULL;
			k2sHash = (k2sHash ^ (unsigned long long)p[1]) * 1099511628211ULL;
			k2sHash = (k2sHash ^ (unsigned long long)p[2]) * 1099511628211ULL;
			k2sHash = (k2sHash ^ (unsigned long long)p[3]) * 1099511628211ULL;
			++k2sSamp;
		}
		unsigned long long k2sMr = k2sSamp ? k2sSr / k2sSamp : 0, k2sMg = k2sSamp ? k2sSg / k2sSamp : 0,
			k2sMb = k2sSamp ? k2sSb / k2sSamp : 0, k2sMa = k2sSamp ? k2sSa / k2sSamp : 0;
		const char *k2sFlag = (k2sMr < 4 && k2sMg < 4 && k2sMb < 4) ? "BLACK" :
			((k2sMr > 250 && k2sMg > 250 && k2sMb > 250) ? "WHITE" : "OK");
		K2SDiagLog("KV5 yuv2rgba ok=1 W=%d H=%d swsRet=%d pitch=%d meanR=%llu meanG=%llu meanB=%llu meanA=%llu cksum=%016llx samp=%llu flag=%s",
			width, height, processed, datasize, k2sMr, k2sMg, k2sMb, k2sMa, k2sHash, (unsigned long long)k2sSamp, k2sFlag);
	}
#endif

	int remain;
	{
		std::lock_guard<std::mutex> lk(m_mtxPicture);
		BitmapPicture &picbuf = m_picture[(m_curPicture + m_usedPicture) & (MAX_BUFFER_COUNT - 1)];
		picbuf.Clear();
		picbuf.width = width;
		picbuf.height = height;
		picbuf.data[0] = data;
		picbuf.pts = pic.pts / DVD_TIME_BASE;
		++m_usedPicture;
		remain = MAX_BUFFER_COUNT - m_usedPicture;
	}

	return remain;
}

void MoviePlayerLayer::BuildGraph(tTJSNI_VideoOverlay* callbackwin, IStream *stream, const tjs_char * streamname, const tjs_char *type, uint64_t size)
{
	m_pCallbackWin = callbackwin;
	m_pPlayer->SetCallback(std::bind(&MoviePlayerLayer::OnPlayEvent, this, std::placeholders::_1, std::placeholders::_2));
	m_pPlayer->OpenFromStream(stream, streamname, type, size);
}

void MoviePlayerLayer::OnPlayEvent(KRMovieEvent msg, void *p)
{
	if (msg == KRMovieEvent::Update) {
		NativeEvent ev(WM_GRAPHNOTIFY);
		ev.WParam = EC_UPDATE;
		int frame; GetFrame(&frame);
		ev.LParam = frame;
		m_pCallbackWin->WndProc(ev); // in the same thread
	} else if (msg == KRMovieEvent::Ended) {
		NativeEvent ev(WM_GRAPHNOTIFY);
		ev.WParam = EC_COMPLETE;
		ev.LParam = 0;
		m_pCallbackWin->PostEvent(ev);
	}
}

void MoviePlayerLayer::Play()
{
	inherit::Play();
	TVPAddContinuousEventHook(this);
}

NS_KRMOVIE_END
