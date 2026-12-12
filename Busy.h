/** \file
	\brief Run a slow call (HTTP) on a worker thread while the GUI thread keeps pumping messages,
	so tSIP stays responsive (calls, repaint) while a contact is saved or deleted.
*/
#ifndef BusyH
#define BusyH

#include <windows.h>
#include <functional>
#include <string>

namespace Busy
{

struct Job
{
	const std::function<std::string()> *fn;
	std::string result;
};

inline DWORD WINAPI JobProc(LPVOID p)
{
	Job *job = static_cast<Job*>(p);
	job->result = (*job->fn)();
	return 0;
}

/** \brief Runs fn on a thread; blocks (with a message loop) until it ends. window is disabled meanwhile.
	\return what fn returned (an error text; empty = success) */
inline std::string Run(HWND window, const std::function<std::string()> &fn)
{
	Job job;
	job.fn = &fn;
	HANDLE thread = CreateThread(NULL, 0, JobProc, &job, 0, NULL);
	if (!thread)
		return fn();		// no thread: run it here
	if (window)
		EnableWindow(window, FALSE);
	HCURSOR prev = SetCursor(LoadCursor(NULL, IDC_WAIT));

	bool quit = false;
	int quitCode = 0;
	for (;;)
	{
		const DWORD r = MsgWaitForMultipleObjects(1, &thread, FALSE, INFINITE, QS_ALLINPUT);
		if (r == WAIT_OBJECT_0)
			break;
		MSG msg;
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT)
			{
				quit = true;		// re-posted below: the thread must be finished first
				quitCode = static_cast<int>(msg.wParam);
				continue;
			}
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}
	CloseHandle(thread);
	SetCursor(prev);
	if (window)
		EnableWindow(window, TRUE);
	if (quit)
		PostQuitMessage(quitCode);
	return job.result;
}

}	// namespace

#endif
