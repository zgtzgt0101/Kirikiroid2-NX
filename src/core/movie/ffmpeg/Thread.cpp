#include "Thread.h"
#include <thread>
#include <stdexcept>
#include <system_error>
#include "MsgIntf.h"
#include "ThreadImpl.h"

#ifdef __SWITCH__
extern "C" void K2SDiagLog(const char *fmt, ...);
#endif

// [K2S V5] number of CThread::entry() threads currently alive (diagnostics only)
// Kept at global scope so the extern "C" symbol matches K2SBootLog's declaration.
static std::atomic<int> g_k2sCThreadAlive(0);
extern "C" int K2SCThreadAliveCount() { return g_k2sCThreadAlive.load(std::memory_order_relaxed); }

NS_KRMOVIE_BEGIN

CThread::CThread()
	: m_bStop(false), m_bRunning(false)
{

}

CThread::~CThread()
{
	if (m_bRunning) {
		StopThread();
	}
	if (m_ThreadId) {
		if (m_ThreadId->joinable()) m_ThreadId->join();
		delete m_ThreadId;
		m_ThreadId = nullptr;
	}
}

void CThread::Create()
{
	if (m_bRunning.exchange(true)) {
		TVPThrowExceptionMessage(TJS_W("thread already in running"));
	}
	m_bStop = false;
	bool k2sCounted = false;
	try {
		if (m_ThreadId) {
			if (m_ThreadId->joinable()) m_ThreadId->join();
			delete m_ThreadId;
			m_ThreadId = nullptr;
		}
		// Count before the thread can start/exit; on failure undo the increment.
		g_k2sCThreadAlive.fetch_add(1, std::memory_order_relaxed);
		k2sCounted = true;
		m_ThreadId = new std::thread(&CThread::entry, this);
	} catch (const std::system_error &e) {
		// [K2S P0] Do not leave a half-created state: Play() may be retried after a
		// transient ENOMEM from pthread_create (reported by TJS as "Not enough space").
		if (k2sCounted) g_k2sCThreadAlive.fetch_sub(1, std::memory_order_relaxed);
#ifdef __SWITCH__
		K2SDiagLog("KV5 cthread create FAIL code=%d what=%s alive=%d", e.code().value(), e.what(), K2SCThreadAliveCount());
#endif
		m_bRunning = false;
		throw;
	} catch (...) {
		if (k2sCounted) g_k2sCThreadAlive.fetch_sub(1, std::memory_order_relaxed);
#ifdef __SWITCH__
		K2SDiagLog("KV5 cthread create FAIL unknown alive=%d", K2SCThreadAliveCount());
#endif
		m_bRunning = false;
		throw;
	}
}

void CThread::StopThread(bool bWait /*= true*/)
{
	m_bStop = true;
	m_StopEvent.notify_all();
	if (m_ThreadId && bWait) {
		if (m_ThreadId->joinable()) m_ThreadId->join();
		delete m_ThreadId;
		m_ThreadId = nullptr;
	}
}

void CThread::Sleep(unsigned int milliseconds)
{
	if (IsCurrentThread()) {
		std::unique_lock<std::mutex> lock(m_mtxStopEvent);
		m_StopEvent.wait_for(lock, std::chrono::milliseconds(milliseconds));
	} else {
		std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
	}
}

bool CThread::IsCurrentThread()
{
	if (!m_ThreadId) return false;
	return m_ThreadId->get_id() == std::this_thread::get_id();
}

int CThread::entry()
{
	OnStartup();
	Process();
	OnExit();
	m_bRunning = false;
	TVPOnThreadExited();
	g_k2sCThreadAlive.fetch_sub(1, std::memory_order_relaxed);
	return 0;
}

NS_KRMOVIE_END
