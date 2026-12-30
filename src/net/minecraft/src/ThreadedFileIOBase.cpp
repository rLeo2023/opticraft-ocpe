#include "ThreadedFileIOBase.h"

#include <algorithm>
#include <cstddef>
#include <chrono>

#include "IThreadedFileIO.h"

#if PLATFORM_PSP
#include <new>
#include <pspkernel.h>
#include <pspthreadman.h>
#include "platform/RenderAPI.h"
#endif

ThreadedFileIOBase ThreadedFileIOBase::threadedIOInstance;

#if PLATFORM_PSP

void ThreadedFileIOBase::pspLock()
{
	if (pspMutexSema >= 0)
		sceKernelWaitSema(pspMutexSema, 1, nullptr);
}

void ThreadedFileIOBase::pspUnlock()
{
	if (pspMutexSema >= 0)
		sceKernelSignalSema(pspMutexSema, 1);
}

int ThreadedFileIOBase::pspWorkerEntry(unsigned int /*args*/, void *argp)
{
	ThreadedFileIOBase *self = *reinterpret_cast<ThreadedFileIOBase **>(argp);
	if (self != nullptr)
	{
		try
		{
			self->run();
		}
		catch (...)
		{
			// Never let an uncaught exception on the I/O thread terminate the PSP process.
		}
	}
	return 0;
}

void ThreadedFileIOBase::ensurePspWorkerStarted()
{
	if (pspWorkerStartAttempted || pspStopping)
		return;
	pspWorkerStartAttempted = true;

	if (pspMutexSema < 0)
		pspMutexSema = sceKernelCreateSema("OptiCraftIOMtx", 0, 1, 1, nullptr);
	if (pspJobSema < 0)
		pspJobSema = sceKernelCreateSema("OptiCraftIOJob", 0, 0, 1024, nullptr);
	if (pspMutexSema < 0 || pspJobSema < 0)
		return;

	// 128 KB stack so zlib compress2() inside RegionFile::write() never overflows.
	// Priority 0x30 sits below the main game thread (32).
	const int thid = sceKernelCreateThread(
		"OptiCraftIO",
		&ThreadedFileIOBase::pspWorkerEntry,
		0x30,
		128 * 1024,
		PSP_THREAD_ATTR_USER,
		nullptr);
	if (thid < 0)
		return;

	ThreadedFileIOBase *selfPtr = this;
	if (sceKernelStartThread(thid, sizeof(selfPtr), &selfPtr) < 0)
	{
		sceKernelDeleteThread(thid);
		return;
	}
	pspWorkerThread = thid;
}

ThreadedFileIOBase::ThreadedFileIOBase()
	: activeTask(nullptr)
	, writeQueuedCounter(0)
	, savedIOCounter(0)
	, isThreadWaiting(false)
	, stopping(false)
{
	// Never spawn a thread during static initialization on PSP (before PspBootstrap::init).
}

ThreadedFileIOBase::~ThreadedFileIOBase()
{
	shutdown();
}

void ThreadedFileIOBase::run()
{
	for (;;)
	{
		SceUInt timeoutUs = 25000;
		if (pspJobSema >= 0)
			sceKernelWaitSema(pspJobSema, 1, &timeoutUs);
		if (pspStopping)
			return;
		processQueue();
	}
}

void ThreadedFileIOBase::processQueue()
{
	std::size_t index = 0;
	while (true)
	{
		IThreadedFileIO *task = nullptr;
		bool waiting = false;
		pspLock();
		if (pspStopping || index >= threadedIOQueue.size())
		{
			activeTask = nullptr;
			pspUnlock();
			return;
		}
		task = threadedIOQueue[index];
		activeTask = task;
		waiting = pspIsWaiting;
		pspUnlock();

		bool hasMore = false;
		if (task != nullptr)
		{
			try
			{
				hasMore = task->writeNextIO();
			}
			catch (const std::bad_alloc &)
			{
				// Transient low heap while saving a chunk: purge VBO pool and retry later.
				renderPspPurgeVboPool();
				hasMore = true;
				sceKernelDelayThread(50000);
			}
			catch (...)
			{
				hasMore = false;
			}
		}

		pspLock();
		activeTask = nullptr;
		if (index < threadedIOQueue.size() && threadedIOQueue[index] == task)
		{
			if (!hasMore)
			{
				if (requeueRequested.erase(task) != 0)
				{
					++index;
				}
				else
				{
					threadedIOQueue.erase(threadedIOQueue.begin() + (std::ptrdiff_t)index);
					++savedIOCounter;
				}
			}
			else
			{
				requeueRequested.erase(task);
				++index;
			}
		}
		pspUnlock();

		if (!waiting)
			sceKernelDelayThread(10000);
		else
			sceKernelDelayThread(500);
	}
}

void ThreadedFileIOBase::queueIO(IThreadedFileIO *task)
{
	if (task == nullptr)
		return;

	ensurePspWorkerStarted();

	if (pspWorkerThread < 0)
	{
		// Fallback: synchronous flush if native PSP worker could not be created.
		while (task->writeNextIO())
		{
		}
		return;
	}

	pspLock();
	if (std::find(threadedIOQueue.begin(), threadedIOQueue.end(), task) != threadedIOQueue.end())
	{
		requeueRequested.insert(task);
		pspUnlock();
		return;
	}
	++writeQueuedCounter;
	threadedIOQueue.push_back(task);
	pspUnlock();

	if (pspJobSema >= 0)
		sceKernelSignalSema(pspJobSema, 1);
}

void ThreadedFileIOBase::waitForFinish()
{
	if (pspWorkerThread < 0)
		return;

	pspLock();
	pspIsWaiting = true;
	const bool doneAlready = pspStopping || (writeQueuedCounter == savedIOCounter && activeTask == nullptr);
	pspUnlock();
	if (doneAlready)
	{
		pspLock();
		pspIsWaiting = false;
		pspUnlock();
		return;
	}

	if (pspJobSema >= 0)
		sceKernelSignalSema(pspJobSema, 1);

	for (;;)
	{
		pspLock();
		const bool done = pspStopping || (writeQueuedCounter == savedIOCounter && activeTask == nullptr);
		if (done)
		{
			pspIsWaiting = false;
			pspUnlock();
			return;
		}
		pspUnlock();
		sceKernelDelayThread(1000);
	}
}

void ThreadedFileIOBase::shutdown()
{
	waitForFinish();

	pspLock();
	stopping = true;
	pspStopping = true;
	const int thid = pspWorkerThread;
	pspWorkerThread = -1;
	pspUnlock();

	if (pspJobSema >= 0)
		sceKernelSignalSema(pspJobSema, 1);

	if (thid >= 0 && thid != sceKernelGetThreadId())
	{
		SceUInt timeout = 2000000;
		if (sceKernelWaitThreadEnd(thid, &timeout) < 0)
			sceKernelTerminateDeleteThread(thid);
		else
			sceKernelDeleteThread(thid);
	}

	if (pspJobSema >= 0)
	{
		sceKernelDeleteSema(pspJobSema);
		pspJobSema = -1;
	}
	if (pspMutexSema >= 0)
	{
		sceKernelDeleteSema(pspMutexSema);
		pspMutexSema = -1;
	}
}

void ThreadedFileIOBase::cancelTask(IThreadedFileIO *task)
{
	if (task == nullptr)
		return;

	if (pspWorkerThread < 0)
		return;

	pspLock();
	requeueRequested.erase(task);
	auto it = std::remove(threadedIOQueue.begin(), threadedIOQueue.end(), task);
	if (it != threadedIOQueue.end())
	{
		std::ptrdiff_t removedCount = std::distance(it, threadedIOQueue.end());
		threadedIOQueue.erase(it, threadedIOQueue.end());
		savedIOCounter += static_cast<long long>(removedCount);
	}
	pspUnlock();

	for (;;)
	{
		pspLock();
		const bool done = pspStopping || activeTask != task;
		pspUnlock();
		if (done)
			return;
		sceKernelDelayThread(1000);
	}
}

#else

ThreadedFileIOBase::ThreadedFileIOBase() :
	activeTask(nullptr), writeQueuedCounter(0), savedIOCounter(0), isThreadWaiting(false), stopping(false),
	worker(&ThreadedFileIOBase::run, this)
{
}

ThreadedFileIOBase::~ThreadedFileIOBase()
{
	{
		std::lock_guard<std::mutex> guard(queueMutex);
		stopping = true;
	}
	queueCondition.notify_all();
	finishCondition.notify_all();
	if (worker.joinable())
		worker.join();
}

void ThreadedFileIOBase::run()
{
	for (;;)
	{
		{
			std::unique_lock<std::mutex> lock(queueMutex);
			queueCondition.wait_for(lock, std::chrono::milliseconds(25), [this]
			{
				return stopping || !threadedIOQueue.empty();
			});
			if (stopping)
				return;
		}
		processQueue();
	}
}

void ThreadedFileIOBase::processQueue()
{
	std::size_t index = 0;
	while (true)
	{
		IThreadedFileIO *task = nullptr;
		bool waiting = false;
		{
			std::lock_guard<std::mutex> guard(queueMutex);
			if (stopping || index >= threadedIOQueue.size())
			{
				activeTask = nullptr;
				return;
			}
			task = threadedIOQueue[index];
			activeTask = task;
			waiting = isThreadWaiting;
		}

		const bool hasMore = task != nullptr && task->writeNextIO();
		{
			std::lock_guard<std::mutex> guard(queueMutex);
			activeTask = nullptr;
			finishCondition.notify_all();
			if (index < threadedIOQueue.size() && threadedIOQueue[index] == task)
			{
				if (!hasMore)
				{
					// queueIO() may race with the transition from writeNextIO()
					// returning false to this removal.  Preserve the task when a
					// producer requested it again during that window; otherwise the
					// newly queued disk write could be left pending forever.
					if (requeueRequested.erase(task) != 0)
					{
						++index;
					}
					else
					{
						threadedIOQueue.erase(threadedIOQueue.begin() + (std::ptrdiff_t)index);
						++savedIOCounter;
						finishCondition.notify_all();
					}
				}
				else
				{
					// Any request made while the task was actively processing is
					// already visible to the task's own pending-work queue.
					requeueRequested.erase(task);
					++index;
				}
			}
		}

		if (!waiting)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		else
			std::this_thread::yield();
	}
}

void ThreadedFileIOBase::queueIO(IThreadedFileIO *task)
{
	if (task == nullptr)
		return;

	{
		std::lock_guard<std::mutex> guard(queueMutex);
		if (std::find(threadedIOQueue.begin(), threadedIOQueue.end(), task) != threadedIOQueue.end())
		{
			requeueRequested.insert(task);
			return;
		}
		++writeQueuedCounter;
		threadedIOQueue.push_back(task);
	}
	queueCondition.notify_one();
}

void ThreadedFileIOBase::waitForFinish()
{
	std::unique_lock<std::mutex> lock(queueMutex);
	isThreadWaiting = true;
	queueCondition.notify_one();
	finishCondition.wait(lock, [this]
	{
		return stopping || (writeQueuedCounter == savedIOCounter && activeTask == nullptr);
	});
	isThreadWaiting = false;
}

void ThreadedFileIOBase::shutdown()
{
	// Finish everything already queued first: unlike the destructor, this
	// runs on exit paths that may have skipped the normal save-and-drain
	// (a caught exception, a crash screen), so pending writes still belong
	// on disk, not discarded with the thread. waitForFinish() returns
	// immediately once stopping is set, so a second call is a no-op.
	waitForFinish();
	{
		std::lock_guard<std::mutex> guard(queueMutex);
		stopping = true;
	}
	queueCondition.notify_all();
	finishCondition.notify_all();
	if (worker.joinable() && worker.get_id() != std::this_thread::get_id())
		worker.join();
}

void ThreadedFileIOBase::cancelTask(IThreadedFileIO *task)
{
	if (task == nullptr)
		return;

	std::unique_lock<std::mutex> lock(queueMutex);
	requeueRequested.erase(task);
	auto it = std::remove(threadedIOQueue.begin(), threadedIOQueue.end(), task);
	if (it != threadedIOQueue.end())
	{
		std::ptrdiff_t removedCount = std::distance(it, threadedIOQueue.end());
		threadedIOQueue.erase(it, threadedIOQueue.end());
		savedIOCounter += static_cast<long long>(removedCount);
		finishCondition.notify_all();
	}

	finishCondition.wait(lock, [this, task]
	{
		return stopping || activeTask != task;
	});
}

#endif // PLATFORM_PSP
