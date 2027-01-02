#include <thread>
#include <atomic>
extern "C" {
#include "libswscale/swscale.h"
}
#include "cocos2d.h"
#include "KRMoviePlayer.h"
#include "VideoCodec.h"
#include "CodecUtils.h"
#include "AudioDevice.h"
#include "WaveMixer.h"
#include "WindowImpl.h"
#include "VideoOvlImpl.h"
#include "cocos2d/YUVSprite.h"

extern std::thread::id TVPMainThreadID;

#ifdef __SWITCH__
extern "C" void K2SDiagLog(const char *fmt, ...);
#endif

// [K2S V5] live overlay player objects (diagnostics only)
static std::atomic<int> g_k2sMoviePlayersAlive(0);
extern "C" int K2SMoviePlayerAliveCount() { return g_k2sMoviePlayersAlive.load(std::memory_order_relaxed); }

NS_KRMOVIE_BEGIN

TVPMoviePlayer::TVPMoviePlayer()
{
	m_pPlayer = new BasePlayer(this);
	g_k2sMoviePlayersAlive.fetch_add(1, std::memory_order_relaxed);
}

TVPMoviePlayer::~TVPMoviePlayer()
{
	delete m_pPlayer;
	g_k2sMoviePlayersAlive.fetch_sub(1, std::memory_order_relaxed);
	// [K2S P1] m_pPlayer deletion above joins all player threads; only then is it
	// safe to free buffers returned to the frame buffer pools.
	ClearFrameBufferPools();
	if (img_convert_ctx) sws_freeContext(img_convert_ctx), img_convert_ctx = nullptr;
}

// ================= [K2S P1] frame buffer pool =================
// Free-list cap (in addition to the up-to-MAX_BUFFER_COUNT frames in m_picture):
// keep a couple of frames for immediate reuse without raising the paused-overlay
// memory floor too much.
static const size_t K2S_POOL_MAX_FREE = 2;

// RGBA buffers (layer mode). Only a buffer allocated for the exact same
// (width,height) may be reused; entries for other resolutions are freed here.
uint8_t *TVPMoviePlayer::AcquireRGBAFrameBuffer(int width, int height)
{
	if (width <= 0 || height <= 0) return nullptr;
	const size_t bytes = (size_t)width * (size_t)height * 4;
	std::lock_guard<std::mutex> lk(m_mtxBufferPool);
	for (size_t i = 0; i < m_freeRGBA.size(); ) {
		if (m_freeRGBA[i].width != width || m_freeRGBA[i].height != height) {
			if (m_freeRGBA[i].data) TJSAlignedDealloc(m_freeRGBA[i].data);
			m_freeRGBA.erase(m_freeRGBA.begin() + i);
		} else {
			++i;
		}
	}
	if (!m_freeRGBA.empty()) {
		uint8_t *p = m_freeRGBA.back().data;
		m_freeRGBA.pop_back();
		return p;
	}
	// TJSAlignedAlloc uses throwing new; a decode-thread std::bad_alloc would
	// otherwise escape to std::terminate (no TJS boundary on the player thread).
	try {
		return (uint8_t*)TJSAlignedAlloc(bytes, 4);
	} catch (...) {
		return nullptr;
	}
}

void TVPMoviePlayer::ReleaseRGBAFrameBuffer(uint8_t *data, int width, int height)
{
	if (!data || width <= 0 || height <= 0) return;
	std::lock_guard<std::mutex> lk(m_mtxBufferPool);
	if (m_freeRGBA.size() < K2S_POOL_MAX_FREE) {
		try {
			RGBAPoolEntry e;
			e.data = data; e.width = width; e.height = height;
			m_freeRGBA.push_back(e);
			return;
		} catch (...) {
			// fall through and free the buffer
		}
	}
	TJSAlignedDealloc(data);
}

// YUV420 plane sets (overlay mode). Same exact-size rule as RGBA.
bool TVPMoviePlayer::AcquireYUVFrameBuffer(int width, int height, uint8_t *out[3])
{
	out[0] = out[1] = out[2] = nullptr;
	if (width <= 0 || height <= 0) return false;
	std::lock_guard<std::mutex> lk(m_mtxBufferPool);
	for (size_t i = 0; i < m_freeYUV.size(); ) {
		if (m_freeYUV[i].width != width || m_freeYUV[i].height != height) {
			for (int p = 0; p < 3; ++p)
				if (m_freeYUV[i].data[p]) TJSAlignedDealloc(m_freeYUV[i].data[p]);
			m_freeYUV.erase(m_freeYUV.begin() + i);
		} else {
			++i;
		}
	}
	if (!m_freeYUV.empty()) {
		YUVPoolEntry e = m_freeYUV.back();
		m_freeYUV.pop_back();
		for (int p = 0; p < 3; ++p) out[p] = e.data[p];
		return true;
	}
	const int yuvw[3] = { width, width / 2, width / 2 };
	const int yuvh[3] = { height, height / 2, height / 2 };
	uint8_t *buf[3] = { nullptr, nullptr, nullptr };
	for (int i = 0; i < 3; ++i) {
		const size_t bytes = (size_t)yuvw[i] * (size_t)yuvh[i];
		try {
			buf[i] = (uint8_t*)TJSAlignedAlloc(bytes ? bytes : 1, 4);
		} catch (...) {
			buf[i] = nullptr;
		}
		if (!buf[i]) {
			for (int j = 0; j < i; ++j)
				if (buf[j]) TJSAlignedDealloc(buf[j]);
			return false;
		}
	}
	for (int p = 0; p < 3; ++p) out[p] = buf[p];
	return true;
}

void TVPMoviePlayer::ReleaseYUVFrameBuffer(uint8_t *data[3], int width, int height)
{
	if (!data || (!data[0] && !data[1] && !data[2])) return;
	if (width > 0 && height > 0) {
		std::lock_guard<std::mutex> lk(m_mtxBufferPool);
		if (m_freeYUV.size() < K2S_POOL_MAX_FREE) {
			try {
				YUVPoolEntry e;
				e.width = width; e.height = height;
				for (int p = 0; p < 3; ++p) e.data[p] = data[p];
				m_freeYUV.push_back(e);
				return;
			} catch (...) {
				// fall through and free the planes
			}
		}
	}
	for (int p = 0; p < 3; ++p)
		if (data[p]) TJSAlignedDealloc(data[p]);
}

void TVPMoviePlayer::ClearFrameBufferPools()
{
	std::lock_guard<std::mutex> lk(m_mtxBufferPool);
	for (size_t i = 0; i < m_freeRGBA.size(); ++i)
		if (m_freeRGBA[i].data) TJSAlignedDealloc(m_freeRGBA[i].data);
	m_freeRGBA.clear();
	for (size_t i = 0; i < m_freeYUV.size(); ++i)
		for (int p = 0; p < 3; ++p)
			if (m_freeYUV[i].data[p]) TJSAlignedDealloc(m_freeYUV[i].data[p]);
	m_freeYUV.clear();
}

void TVPMoviePlayer::Release()
{
	if (RefCount == 1)
		delete this;
	else
		RefCount--;
}

void TVPMoviePlayer::SetPosition(uint64_t tick)
{
	m_pPlayer->SeekTime(tick);
}

void TVPMoviePlayer::GetPosition(uint64_t *tick)
{
	if (tick) *tick = m_pPlayer->GetTime();
}

void TVPMoviePlayer::GetStatus(tTVPVideoStatus *status)
{
	if (m_pPlayer->IsStop()) *status = vsStopped;
	else if (m_pPlayer->GetSpeed() == 0) *status = vsPaused;
	else *status = vsPlaying;
	//	else *status = vsProcessing;
}

void TVPMoviePlayer::Rewind()
{
	SetPosition(0);
}

void TVPMoviePlayer::SetFrame(int f)
{
	// TODO seek accurately
	m_pPlayer->SeekTime(f / m_pPlayer->GetFPS() * DVD_PLAYSPEED_NORMAL);
}

void TVPMoviePlayer::GetFrame(int *f)
{
	*f = m_pPlayer->GetCurrentFrame();
}

void TVPMoviePlayer::GetFPS(double *f)
{
	*f = m_pPlayer->GetFPS();
}

void TVPMoviePlayer::GetNumberOfFrame(int *f)
{
	*f = m_pPlayer->GetTotalTime() * m_pPlayer->GetFPS() / DVD_PLAYSPEED_NORMAL;
}

void TVPMoviePlayer::GetTotalTime(int64_t *t)
{
	*t = m_pPlayer->GetTotalTime();
}

void TVPMoviePlayer::GetVideoSize(long *width, long *height)
{
	m_pPlayer->GetVideoSize(width, height);
}

void TVPMoviePlayer::SetPlayRate(double rate) {
	m_pPlayer->SetSpeed(rate);
}

void TVPMoviePlayer::GetPlayRate(double *rate) {
	*rate = m_pPlayer->GetSpeed();
}

iTVPSoundBuffer* TVPMoviePlayer::GetSoundDevice() {
	IDVDStreamPlayerAudio *audioplayer = m_pPlayer->GetAudioPlayer();
	if (!audioplayer) return nullptr;
	IAEStream *audiostream = audioplayer->GetOutputDevice()->m_pAudioStream;
	if (!audiostream) return nullptr;
	return audiostream->GetNativeImpl();
}

void TVPMoviePlayer::GetAudioBalance(long *balance)
{
	iTVPSoundBuffer* alsound = GetSoundDevice();
	if (alsound) {
		*balance = alsound->GetPan() * 100000;
	}
}

void TVPMoviePlayer::SetAudioBalance(long balance)
{
	iTVPSoundBuffer* alsound = GetSoundDevice();
	if (alsound) {
		alsound->SetPan(balance / 100000.0f);
	}
}

void TVPMoviePlayer::SetAudioVolume(long volume)
{
	iTVPSoundBuffer* alsound = GetSoundDevice();
	if (alsound) alsound->SetVolume(volume / 100000.f);
}

void TVPMoviePlayer::GetAudioVolume(long *volume)
{
	iTVPSoundBuffer* alsound = GetSoundDevice();
	if (alsound) *volume = alsound->GetVolume() * 100000;
}

void TVPMoviePlayer::GetNumberOfAudioStream(unsigned long *streamCount) {
	*streamCount = m_pPlayer->GetAudioStreamCount();
}

void TVPMoviePlayer::SelectAudioStream(unsigned long iStream) {
	m_pPlayer->GetMessageQueue().Put(new CDVDMsgPlayerSetAudioStream(iStream));
	m_pPlayer->SynchronizeDemuxer();
}

void TVPMoviePlayer::GetEnableAudioStreamNum(long *num) {
	*num = m_pPlayer->GetAudioStream();
}

void TVPMoviePlayer::DisableAudioStream(void) {
	// TODO
}

void TVPMoviePlayer::GetNumberOfVideoStream(unsigned long *streamCount) {
	*streamCount = m_pPlayer->GetVideoStreamCount();
}

void TVPMoviePlayer::SelectVideoStream(unsigned long iStream) {
	m_pPlayer->GetMessageQueue().Put(new CDVDMsgPlayerSetVideoStream(iStream));
	m_pPlayer->SynchronizeDemuxer();
}

void TVPMoviePlayer::GetEnableVideoStreamNum(long *num) {
	*num = m_pPlayer->GetVideoStream();
}

int TVPMoviePlayer::WaitForBuffer(volatile std::atomic_bool&bStop, int timeout)
{
	int remainBuf = MAX_BUFFER_COUNT - m_usedPicture;
	if (remainBuf > 0) return remainBuf;
	std::unique_lock<std::mutex> lk(m_mtxPicture);
	while (!bStop && MAX_BUFFER_COUNT <= m_usedPicture && timeout > 0) {
		timeout -= 10;
		m_condPicture.wait_for(lk, std::chrono::milliseconds(10));
	}
	return MAX_BUFFER_COUNT - m_usedPicture - 1;
}

void TVPMoviePlayer::Flush()
{
	std::unique_lock<std::mutex> lk(m_mtxPicture);
	for (int i = 0; i < MAX_BUFFER_COUNT; ++i) {
		m_picture[i].Clear();
	}
	m_curpts = 0.0;
	m_usedPicture = 0;
}

void TVPMoviePlayer::FrameMove()
{
	m_pPlayer->FrameMove();
}

void TVPMoviePlayer::SetLoopSegement(int beginFrame, int endFrame)
{
	m_pPlayer->SetLoopSegement(beginFrame, endFrame);
}

int TVPMoviePlayer::AddVideoPicture(DVDVideoPicture &pic, int index)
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
	if (width != m_diagLastW || height != m_diagLastH) {
		K2SDiagLog("KV5 vid decode out mode=overlay W=%d H=%d fmt=%d lines=%d/%d/%d",
			width, height, (int)pic.format, pic.iLineSize[0], pic.iLineSize[1], pic.iLineSize[2]);
		m_diagLastW = width; m_diagLastH = height;
	}
#endif
	// [K2S P1] Reuse an exact-size YUV420 buffer set from this overlay's pool.
	uint8_t *yuvdata[3] = { nullptr, nullptr, nullptr };
	if (!AcquireYUVFrameBuffer(width, height, yuvdata)) {
#ifdef __SWITCH__
		K2SDiagLog("KV5 vid buffer FAIL mode=overlay W=%d H=%d", width, height);
#endif
		return -1;
	}
	// YUV data passthrough
	int yuvwidth[3] = { width, width / 2, width / 2 };
	int yuvheight[3] = { height, height / 2, height / 2 };
	for (int i = 0; i < 3; ++i) {
		int size = yuvwidth[i] * yuvheight[i];
		if (yuvwidth[i] == pic.iLineSize[i]) {
			if (size) memcpy(yuvdata[i], pic.data[i], size);
		} else {
			uint8_t *d = yuvdata[i], *s = pic.data[i];
			for (int y = 0; y < yuvheight[i]; ++y) {
				memcpy(d, s, yuvwidth[i]);
				d += yuvwidth[i];
				s += pic.iLineSize[i];
			}
		}
	}

	{
		std::lock_guard<std::mutex> lk(m_mtxPicture);
		BitmapPicture &picbuf = m_picture[(m_curPicture + m_usedPicture) & (MAX_BUFFER_COUNT - 1)];
		picbuf.Clear();
		picbuf.width = width;
		picbuf.height = height;
		for (int i = 0; i < sizeof(yuvdata) / sizeof(yuvdata[0]); ++i) {
			picbuf.yuv[i] = yuvdata[i];
		}
		picbuf.pts = pic.pts / DVD_TIME_BASE;
		++m_usedPicture;
		return MAX_BUFFER_COUNT - m_usedPicture;
	}

	// 	const static std::string sckey("present");
	// 	m_pRootNode->scheduleOnce(std::bind(&PlayerOverlay::PresentPicture, this, std::placeholders::_1), 0, sckey);
}


VideoPresentOverlay::~VideoPresentOverlay()
{
	ClearNode();
}

void VideoPresentOverlay::ClearNode()
{
	if (m_pRootNode) {
		m_pRootNode->removeFromParent(), m_pRootNode = nullptr;
		m_pSprite = nullptr;
	}
}

void VideoPresentOverlay::PresentPicture(float dt)
{
	BitmapPicture pic;
	// [K2S P1] Return the presented/skipped YUV frame to the exact-size pool.
	auto releasePicYUV = [this, &pic]() {
		if (pic.yuv[0] || pic.yuv[1] || pic.yuv[2]) {
			ReleaseYUVFrameBuffer(pic.yuv, pic.width, pic.height);
			pic.yuv[0] = pic.yuv[1] = pic.yuv[2] = nullptr;
		}
	};
	if (!m_usedPicture) {
		return;
	} else {
		std::lock_guard<std::mutex> lk(m_mtxPicture);
		BitmapPicture &picbuf = m_picture[m_curPicture];
		// check pts
		if (m_curpts == 0.0) {
			m_curpts = picbuf.pts;
		} else {
			m_curpts += dt;
			if (picbuf.pts > m_curpts) { // present in future
				return;
			}
		}
		do { // skip frame
			releasePicYUV();
			m_picture[m_curPicture].swap(pic);
			m_curPicture = (m_curPicture + 1) & (MAX_BUFFER_COUNT - 1);
			--m_usedPicture;
		} while (m_usedPicture > 0 && m_curpts >= m_picture[m_curPicture].pts);
		assert(m_usedPicture >= 0);
		m_condPicture.notify_all();
	}
	FrameMove();
	if (!pic.rgba) {
		releasePicYUV();
		return;
	}
	if (!Visible) {
		m_pRootNode->setVisible(false);
		releasePicYUV();
		return;
	} else {
		m_pRootNode->setVisible(true);
	}
	if (!m_pSprite) {
		m_pSprite = TVPYUVSprite::create();
		m_pSprite->setAnchorPoint(cocos2d::Vec2(0, 1));
		m_pRootNode->addChild(m_pSprite);
	}
	cocos2d::Size videoSize(pic.width, pic.height);
	m_pSprite->updateTextureData(
		pic.data[0], pic.width, pic.height,
		pic.data[1], pic.width / 2, pic.height / 2,
		pic.data[2], pic.width / 2, pic.height / 2
		);
	releasePicYUV();
	const tTVPRect & rc = GetBounds();
	float scaleX = rc.get_width() / videoSize.width;
	float scaleY = rc.get_height() / videoSize.height;
	if (scaleX != m_pSprite->getScaleX())
		m_pSprite->setScaleX(scaleX);
	if (scaleY != m_pSprite->getScaleY())
		m_pSprite->setScaleY(scaleY);
	cocos2d::Vec2 pos = m_pSprite->getPosition();
	int top = m_pRootNode->getParent()->getContentSize().height - rc.top;
	if ((int)pos.x != rc.left || (int)pos.y != top) {
		m_pSprite->setPosition(rc.left, top);
	}
}

void KRMovie::VideoPresentOverlay::Play()
{
	if (m_pSprite) m_pSprite->setVisible(true);
	TVPMoviePlayer::Play();
}

void KRMovie::VideoPresentOverlay::Stop()
{
	if (m_pSprite) m_pSprite->setVisible(false);
	TVPMoviePlayer::Stop();
}

MoviePlayerOverlay::~MoviePlayerOverlay()
{
	assert(std::this_thread::get_id() == TVPMainThreadID);
	delete m_pPlayer; m_pPlayer = nullptr;
}

void MoviePlayerOverlay::SetWindow(tTJSNI_Window* window)
{
	ClearNode();
	m_pOwnerWindow = window;
	cocos2d::Node *parent = m_pOwnerWindow->GetForm()->GetPrimaryArea();
	parent->addChild((m_pRootNode = cocos2d::Node::create()));
	m_pRootNode->setContentSize(cocos2d::Size::ZERO);
	const static std::string sckey("update video");
	m_pRootNode->schedule([this](float dt){
		PresentPicture(dt);
		//		m_renderManager.Render();
	}, sckey);
}

void MoviePlayerOverlay::BuildGraph(tTJSNI_VideoOverlay* callbackwin, IStream *stream, const tjs_char * streamname, const tjs_char *type, uint64_t size)
{
	m_pCallbackWin = callbackwin;
	m_pPlayer->SetCallback(std::bind(&MoviePlayerOverlay::OnPlayEvent, this, std::placeholders::_1, std::placeholders::_2));
	m_pPlayer->OpenFromStream(stream, streamname, type, size);
}

const tTVPRect & MoviePlayerOverlay::GetBounds()
{
	return m_pCallbackWin->GetBounds();
}

void KRMovie::MoviePlayerOverlay::SetVisible(bool b)
{
	VideoPresentOverlay::SetVisible(b);
	if (m_pRootNode) {
		m_pRootNode->setVisible(b);
	}
}

void MoviePlayerOverlay::OnPlayEvent(KRMovieEvent msg, void *p)
{
	if (msg == KRMovieEvent::Ended) {
		NativeEvent ev(WM_GRAPHNOTIFY);
		ev.WParam = EC_COMPLETE;
		ev.LParam = 0;
		m_pCallbackWin->PostEvent(ev);
	}
}

void VideoPresentOverlay::BitmapPicture::swap(BitmapPicture &r)
{
	std::swap(data, r.data);
	std::swap(width, r.width);
	std::swap(height, r.height);
}

void TVPMoviePlayer::BitmapPicture::Clear()
{
	for (int i = 0; i < sizeof(data) / sizeof(data[0]); ++i)
		if (data[i]) TJSAlignedDealloc(data[i]), data[i] = nullptr;
}

void VideoPresentOverlay2::SetRootNode(cocos2d::Node *node)
{
	ClearNode();
	m_pRootNode = node;
}

VideoPresentOverlay2 * VideoPresentOverlay2::create()
{
	return new VideoPresentOverlay2;
}

NS_KRMOVIE_END
