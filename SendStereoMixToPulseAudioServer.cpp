//#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h> // Notification Area Icon
#include <wchar.h>
#include <AudioClient.h>
#include <mfapi.h>
#include <mmdeviceapi.h>

#include "SendStereoMixToPulseAudioServer.h"

#include <pulse/simple.h> // PulseAudio pa_simple API
#include <pulse/error.h>

#pragma comment(lib, "libpulse-simple.dll.a")
#pragma comment(lib, "avrt.lib")   // multimedia class scheduler Thread Priority
#pragma comment(lib, "mfplat.lib") // Media Foundation WASAPI

HINSTANCE g_hInst;
char g_PulseAudioServerAddress[100];
WCHAR g_szServerAddressW[100] = L"";
HWND g_hStatsDlg = NULL;
volatile BOOL g_working = TRUE;
LPCWSTR g_szTitle = L"Send StereoMix to Pulseaudio server";
LPCWSTR g_szWindowClass = L"SendStereoMixToPulseAudioServer";
HICON g_PULSEAUDIOICON;
HICON g_PULSEAUDIOICONGRAY;
NOTIFYICONDATA nid = { 0 };
#define LATENCYMSBUFSIZE 128
#define BARGRAPH_WIDTH LATENCYMSBUFSIZE // one pixel column per buffered sample
#define BARGRAPH_HEIGHT 48
volatile int g_latencyMsBufPos = 0;
volatile int g_latencyMsBuf[LATENCYMSBUFSIZE];
volatile int g_transmittedPacketCounter = 0;
volatile int g_discontinuityCounter = 0;
volatile int g_silenceCounter = 0;
volatile int g_latencyMsMax = 0;

static BOOL NotifyIcon_SetTipText(CONST WCHAR *format, ...)
{
    if (!format) return FALSE;

    va_list args;
    va_start(args, format);
    int ret = vswprintf_s(nid.szTip, _countof(nid.szTip), format, args);
    va_end(args);

    nid.uFlags = NIF_TIP | NIF_INFO;
    wcscpy_s(nid.szInfo, _countof(nid.szInfo), nid.szTip);
    return Shell_NotifyIcon(NIM_MODIFY, &nid);
}

static BOOL NotifyIcon_SetIcon(HICON hIcon)
{
    nid.uFlags = NIF_ICON;
    nid.hIcon = hIcon;
    return Shell_NotifyIcon(NIM_MODIFY, &nid);
}

#define GOTO_IF_FAILED_UPDATE_TIP(expr, label) \
    do { \
        const HRESULT _hr = (expr); \
        if (FAILED(_hr)) { \
            NotifyIcon_SetTipText(L"ERROR: %S failed with HRESULT=0x%08lx", L ## #expr, _hr); \
            goto label; \
        } \
    } while(0)


static DWORD WINAPI StreamThread(LPVOID lpParam)
{
    // AvThreadPriority
    HANDLE hAvTaskThread = nullptr;
    DWORD dwAvTaskIndex = 0;

    // WASAPI
    IMMDeviceEnumerator* pEnumerator = nullptr;
    IMMDevice* pDevice = nullptr;
    WAVEFORMATEX WaveCaptureFormat = { 0 };
    IAudioClient* pAudioClient = nullptr;
    IAudioCaptureClient* pAudioCaptureClient = nullptr;
    HANDLE hCaptureReady = nullptr;

    // pulseaudio
    int pa_error=0;
    pa_simple* s = NULL;

    GOTO_IF_FAILED_UPDATE_TIP(CoInitializeEx(nullptr, COINIT_MULTITHREADED), finish);
    GOTO_IF_FAILED_UPDATE_TIP(MFStartup(MF_VERSION, MFSTARTUP_LITE), finish);

    // Set high priority
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    hAvTaskThread = AvSetMmThreadCharacteristicsW(L"Pro Audio", &dwAvTaskIndex);
    if (hAvTaskThread)
    {
        AvSetMmThreadPriority(hAvTaskThread, AVRT_PRIORITY_CRITICAL);
    }

    GOTO_IF_FAILED_UPDATE_TIP(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), (void**)&pEnumerator), finish);

    GOTO_IF_FAILED_UPDATE_TIP(pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice), finish);

    GOTO_IF_FAILED_UPDATE_TIP(pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        (void**)&pAudioClient), finish);

    WaveCaptureFormat.wFormatTag = WAVE_FORMAT_PCM;
    WaveCaptureFormat.nChannels = 2;
    WaveCaptureFormat.nSamplesPerSec = 48000;
    WaveCaptureFormat.wBitsPerSample = 16;
#define BITS_PER_BYTE 8
    WaveCaptureFormat.nBlockAlign = WaveCaptureFormat.nChannels * WaveCaptureFormat.wBitsPerSample / BITS_PER_BYTE;
    WaveCaptureFormat.nAvgBytesPerSec = WaveCaptureFormat.nSamplesPerSec * WaveCaptureFormat.nBlockAlign;

    GOTO_IF_FAILED_UPDATE_TIP(pAudioClient->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        (REFERENCE_TIME)2'000'000, // request shared audiodata buffer 2'000'000 = 0.2s 
        0,
        &WaveCaptureFormat,
        nullptr), finish);

    GOTO_IF_FAILED_UPDATE_TIP(pAudioClient->GetService(__uuidof(IAudioCaptureClient),
        (void**)&pAudioCaptureClient), finish);

    // Set event callback handle for audiodata ready notifications
    hCaptureReady = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (hCaptureReady == nullptr)
    {
        NotifyIcon_SetTipText(L"ERROR: CreateEvent failed.");
        goto finish;
    }
    GOTO_IF_FAILED_UPDATE_TIP(pAudioClient->SetEventHandle(hCaptureReady), finish);

    // PulseAudio Sample format to use
    pa_sample_spec spec;
    spec.format = PA_SAMPLE_S16LE;
    spec.rate = WaveCaptureFormat.nSamplesPerSec;
    spec.channels = (uint8_t)WaveCaptureFormat.nChannels;

    // Windows audio engine runs with a periodicity of 10ms by default.
    // so minreq is set to 10ms
    // Audio lag less than 40ms is generally unnoticed 
    // We need HW buf 30ms + 10ms for WASAPI and network data transfer
    // If tlength is set to 80ms and minreq is set to 10ms
    // Pulseaudio server sets HW buf to (80-10*2)/2 = 30ms
    pa_buffer_attr attr;
    attr.maxlength = (uint32_t) -1;
    attr.tlength = pa_usec_to_bytes(80000, &spec);
    attr.prebuf = (uint32_t) -1;
    attr.minreq = pa_usec_to_bytes(10000, &spec);

    if (!(s = pa_simple_new(g_PulseAudioServerAddress, "SendStereoMixToPulseAudioServer.exe", PA_STREAM_PLAYBACK,
        NULL, "StereoMix", &spec, NULL, &attr, &pa_error)))
    {
        NotifyIcon_SetTipText(L"ERROR: pa_simple_new() failed: %S", pa_strerror(pa_error));
        goto finish;
    }

    GOTO_IF_FAILED_UPDATE_TIP(pAudioClient->Start(), finish);

    NotifyIcon_SetTipText(L"Connected to Pulseaudio@%S.\nStreaming.", g_PulseAudioServerAddress);
    NotifyIcon_SetIcon(g_PULSEAUDIOICON);

    while (g_working)
    {
        // Wait for capture ready event with timeout
        DWORD WaitStatus = WaitForSingleObject(hCaptureReady, 10000);
        if (WaitStatus != WAIT_OBJECT_0)
        {
            if (WaitStatus == WAIT_TIMEOUT)
            {
                // No audio data for 10 seconds, continue waiting
                continue;
            }
            else
            {
                break; // something went wrong
            }
        }

        // Process all available packets
        UINT32 FramesInNextPacket = 0;
        int PacketsInSeries = 0;
        HRESULT hr = pAudioCaptureClient->GetNextPacketSize(&FramesInNextPacket);
        while (SUCCEEDED(hr) && FramesInNextPacket > 0)
        {
            BYTE* pData = nullptr;
            UINT32 FramesToRead = 0;
            DWORD flags = 0;
            UINT64 DevicePosition = 0;
            UINT64 QPCPosition = 0;

            hr = pAudioCaptureClient->GetBuffer(&pData, &FramesToRead, &flags, &DevicePosition, &QPCPosition);
            if (SUCCEEDED(hr))
            {
                if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)
                {
                    g_discontinuityCounter = g_discontinuityCounter + 1;
                }

                if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
                {
                    g_silenceCounter = g_silenceCounter + 1;
                }
                else
                {
                    if (++PacketsInSeries > 20)
                    {
                        // Do not send one packet to PulseAudio server.
                        // Due to network or cpu heavy load, program can not send all audio data
                        // thus audio delay occur, to fix that, skip one packet of audio data
                    }
                    else
                    {
                        pa_usec_t latency = pa_simple_get_latency(s, &pa_error);
                        if (latency == (pa_usec_t)-1)
                        {
                        } else {
                            g_latencyMsBufPos = (g_latencyMsBufPos + 1) % LATENCYMSBUFSIZE;
                            g_latencyMsBuf[g_latencyMsBufPos] = latency / 1000; // us to ms
                            if (g_latencyMsBuf[g_latencyMsBufPos] > g_latencyMsMax)
                            {
                                g_latencyMsMax = g_latencyMsBuf[g_latencyMsBufPos];
                            }
                        }
                        UINT32 BufferSize = FramesToRead * WaveCaptureFormat.nBlockAlign;
                        // pa_simple_write - is blocking until all data has been transmitted
                        if (pa_simple_write(s, pData, (size_t)BufferSize, &pa_error) < 0)
                        {
                            NotifyIcon_SetTipText(L"ERROR: pa_simple_write() failed: %S", pa_strerror(pa_error));
                            goto finish;
                        }
                        g_transmittedPacketCounter = g_transmittedPacketCounter + 1;
                    }
                }
                pAudioCaptureClient->ReleaseBuffer(FramesToRead);
            }
            hr = pAudioCaptureClient->GetNextPacketSize(&FramesInNextPacket);
        }
    }
    // Make sure that every single sample was played. Error handling does not matter.
    pa_simple_drain(s, &pa_error);
    NotifyIcon_SetTipText(L"Idle.");
finish:
    if (pAudioClient) pAudioClient->Stop();
    if (s) pa_simple_free(s);
    if (pAudioCaptureClient) pAudioCaptureClient->Release();
    if (pAudioClient) pAudioClient->Release();
    if (pDevice) pDevice->Release();
    if (pEnumerator) pEnumerator->Release();
    if (hCaptureReady) CloseHandle(hCaptureReady);

    if (hAvTaskThread) AvRevertMmThreadCharacteristics(hAvTaskThread);
    MFShutdown();
    CoUninitialize();

    NotifyIcon_SetIcon(g_PULSEAUDIOICONGRAY);
    g_working = FALSE;
    PostMessage(nid.hWnd, WM_COMMAND, IDM_STOPSTREAMING, 0); // Update popup menu

    return 0;
}

static void Statistics_Reset(void)
{
    g_transmittedPacketCounter = 0;
    g_discontinuityCounter = 0;
    g_silenceCounter = 0;
    g_latencyMsMax = 0;
    g_latencyMsBufPos = 0;
    for (int i = 0; i < LATENCYMSBUFSIZE; ++i)
    {
        g_latencyMsBuf[i] = 0;
    }
}

// Draws latency history of g_latencyMsBuf into a new BARGRAPH_WIDTH x BARGRAPH_HEIGHT bitmap.
// Caller owns returned HBITMAP and must DeleteObject() it, the static control does not.
static HBITMAP Statistics_CreateLatencyBargraph(void)
{
    int pos = g_latencyMsBufPos; // snapshot: capture thread advances it while the loop runs

    int scale = g_latencyMsMax; // highest latency fills whole graph height
    if (scale < 1)
    {
        scale = 1;
    }

    HDC hScreen = GetDC(NULL);
    HDC hMem = CreateCompatibleDC(hScreen);
    HBITMAP hBmp = CreateCompatibleBitmap(hScreen, BARGRAPH_WIDTH, BARGRAPH_HEIGHT);
    HBITMAP hBmpOld = (HBITMAP)SelectObject(hMem, hBmp);

    RECT rc = { 0, 0, BARGRAPH_WIDTH, BARGRAPH_HEIGHT };
    HBRUSH hBrushBackground = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(hMem, &rc, hBrushBackground);
    DeleteObject(hBrushBackground);

    HPEN hPenNormal = CreatePen(PS_SOLID, 1, RGB(0, 120, 215));
    HPEN hPenCurrent = CreatePen(PS_SOLID, 1, RGB(255, 60, 60));
    HPEN hPenOld = (HPEN)SelectObject(hMem, hPenNormal);

    for (int x = 0; x < BARGRAPH_WIDTH; ++x)
    {
        int yTop = BARGRAPH_HEIGHT - 1 - (BARGRAPH_HEIGHT - 1) * g_latencyMsBuf[x] / scale;
        SelectObject(hMem, (x == pos) ? hPenCurrent : hPenNormal);
        MoveToEx(hMem, x, BARGRAPH_HEIGHT - 1, NULL);
        LineTo(hMem, x, yTop - 1); // LineTo does not draw endpoint, so bar also covers yTop
    }

    SelectObject(hMem, hPenOld);
    DeleteObject(hPenNormal);
    DeleteObject(hPenCurrent);
    SelectObject(hMem, hBmpOld);
    DeleteDC(hMem);
    ReleaseDC(NULL, hScreen);

    return hBmp;
}

static INT_PTR CALLBACK DialogBoxProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
    UNREFERENCED_PARAMETER(lParam);
    switch (message)
    {
    case WM_INITDIALOG:
        g_hStatsDlg = hDlg;
        SetDlgItemTextW(hDlg, IDC_STAT_SERVER, g_szServerAddressW);
        SetTimer(hDlg, IDT_STATS_UPDATE, 500, NULL);
        SendMessage(hDlg, WM_TIMER, IDT_STATS_UPDATE, 0); // fill fields without waiting
        return TRUE;

    case WM_TIMER:
        if (wParam == IDT_STATS_UPDATE)
        {
            SetDlgItemTextW(hDlg, IDC_STAT_STATUS, g_working ? L"Streaming." : L"Idle.");
            SetDlgItemInt(hDlg, IDC_STAT_TRANSMITTED, (UINT)g_transmittedPacketCounter, FALSE);
            SetDlgItemInt(hDlg, IDC_STAT_DISCONTINUITIES, (UINT)g_discontinuityCounter, FALSE);
            SetDlgItemInt(hDlg, IDC_STAT_SILENCE, (UINT)g_silenceCounter, FALSE);
            SetDlgItemInt(hDlg, IDC_STAT_LATENCY_MAX, (UINT)g_latencyMsMax, FALSE);
            SetDlgItemInt(hDlg, IDC_STAT_LATENCY_CURRENT, (UINT)g_latencyMsBuf[g_latencyMsBufPos], FALSE);

            HBITMAP hBmpGraph = Statistics_CreateLatencyBargraph();
            HBITMAP hBmpPrevious = (HBITMAP)SendDlgItemMessageW(hDlg, IDC_STAT_GRAPH, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)hBmpGraph);
            if (hBmpPrevious) // static control does not free bitmap set by STM_SETIMAGE
            {
                DeleteObject(hBmpPrevious);
            }
            return TRUE;
        }
        return FALSE;

    case WM_COMMAND: // Close button and Esc
        if (LOWORD(wParam) == IDCANCEL)
        {
            KillTimer(hDlg, IDT_STATS_UPDATE);
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        return FALSE;

    case WM_CLOSE: // caption close button
        KillTimer(hDlg, IDT_STATS_UPDATE);
        EndDialog(hDlg, 0);
        return TRUE;

    case WM_DESTROY:
        KillTimer(hDlg, IDT_STATS_UPDATE);
        HBITMAP hBmpGraph = (HBITMAP)SendDlgItemMessageW(hDlg, IDC_STAT_GRAPH, STM_GETIMAGE, IMAGE_BITMAP, 0);
        if (hBmpGraph) // last graph bitmap
        {
            DeleteObject(hBmpGraph);
        }
        g_hStatsDlg = NULL;
        return FALSE;
    }
    return FALSE;
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    static HMENU hPopupMenu;
    static HANDLE hStreamingThread;
    switch (message)
    {
    case WM_CREATE:
        hPopupMenu = CreatePopupMenu();
        AppendMenu(hPopupMenu, MF_STRING, IDM_STARTSTREAMING, L"Start streaming");
        AppendMenu(hPopupMenu, MF_SEPARATOR, 0, NULL);
        AppendMenu(hPopupMenu, MF_STRING, IDM_STATISTICS, L"Statistics...");
        AppendMenu(hPopupMenu, MF_STRING, IDM_EXIT, L"Exit Program");
        SendMessage(hWnd, WM_COMMAND, IDM_STARTSTREAMING, 0); // Autostart streaming
        break;
    case WM_TRAYMSG: // Message from tray icon
        switch (lParam) {
        case WM_RBUTTONUP: // Right click - show context menu
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(hWnd); // Bring window to foreground so menu doesn't vanish immediately
            TrackPopupMenu(hPopupMenu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hWnd, NULL);
            break;
        case WM_LBUTTONUP:
            break;
        }
        break;
    case WM_COMMAND:
        switch (LOWORD(wParam))
        {
        case IDM_STARTSTREAMING:
            if (hStreamingThread != NULL) {
                CloseHandle(hStreamingThread);
                hStreamingThread = NULL;
            }
            Statistics_Reset();
            g_working = TRUE;
            hStreamingThread = CreateThread(NULL, 0, StreamThread, NULL, 0, NULL);
            if (hStreamingThread == NULL)
            {
                g_working = FALSE;
            }
            else
            {
                ModifyMenu(hPopupMenu, 0, MF_BYPOSITION | MF_STRING, IDM_STOPSTREAMING, L"Stop streaming");
            }
            break;
        case IDM_STOPSTREAMING:
            g_working = FALSE;
            ModifyMenu(hPopupMenu, 0, MF_BYPOSITION | MF_STRING, IDM_STARTSTREAMING, L"Start streaming");
            break;
        case IDM_STATISTICS:
            // Statistics dialog modal loop also dispatches tray icon messages,
            // so a second click can get here while the dialog is still open.
            if (g_hStatsDlg != NULL)
            {
                SetForegroundWindow(g_hStatsDlg);
                break;
            }
            DialogBoxParam(g_hInst, MAKEINTRESOURCE(IDD_STATISTICS), hWnd, DialogBoxProc, 0);
            break;
        case IDM_EXIT:
            g_working = FALSE;
            if (g_hStatsDlg != NULL) // close dialog, so its timer cannot fire during shutdown
            {
                EndDialog(g_hStatsDlg, 0);
                g_hStatsDlg = NULL;
            }
            WaitForSingleObject(hStreamingThread, 10'000); // wait thread exit max 10s
            CloseHandle(hStreamingThread);
            DestroyMenu(hPopupMenu);
            DestroyWindow(hWnd);
            break;
        default:
            return DefWindowProc(hWnd, message, wParam, lParam);
        }
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        break;
    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
    return 0;
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPWSTR    lpCmdLine,
    _In_ int       nCmdShow)
{
    UNREFERENCED_PARAMETER(hPrevInstance);

    g_hInst = hInstance;

    if (NULL != FindWindow(g_szWindowClass, NULL)) {
        return -1;
    }

    if (lstrlen(lpCmdLine) < 1) {
        MessageBox(NULL, L"Error!\nUsage : SendStereoMixToPulseAudioServer.exe Name/IP", g_szTitle, MB_ICONERROR);
        return -1;
    }
    wcsncpy_s(g_szServerAddressW, _countof(g_szServerAddressW), lpCmdLine, _TRUNCATE);
    wcstombs_s(NULL, g_PulseAudioServerAddress, sizeof(g_PulseAudioServerAddress), lpCmdLine, sizeof(g_PulseAudioServerAddress) - 1);

    g_PULSEAUDIOICON     = LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_PULSEAUDIOICON));
    g_PULSEAUDIOICONGRAY = LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_PULSEAUDIOICONGRAY));

    WNDCLASS wc = { 0 };
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = g_hInst;
    wc.hIcon = g_PULSEAUDIOICON;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = g_szWindowClass;
    RegisterClass(&wc);

    HWND hWnd = CreateWindowEx(WS_EX_NOACTIVATE, g_szWindowClass, g_szTitle,
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        NULL, NULL, g_hInst, NULL);
    if (!hWnd) {
        MessageBox(NULL, L"Failed to create window", g_szTitle, MB_ICONERROR);
        return FALSE;
    }

    nid.cbSize = sizeof(NOTIFYICONDATA);
    nid.hWnd = hWnd;
    nid.uID = 100; // not used
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYMSG; // Message sent to Window Proc on clicks
    nid.hIcon = g_PULSEAUDIOICONGRAY;  // Set gray Pulseaudio logo to tray icon at startup
    nid.hBalloonIcon = g_PULSEAUDIOICON;
//    wcscpy_s(nid.szInfoTitle, _countof(nid.szInfoTitle), g_szTitle);
    wcscpy_s(nid.szTip, _countof(nid.szTip), g_szTitle );
    Shell_NotifyIcon(NIM_ADD, &nid);   // Show tray icon

    MSG msg = { 0 };
    while (GetMessage(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    Shell_NotifyIcon(NIM_DELETE, &nid);
    return (int)msg.wParam;
}
