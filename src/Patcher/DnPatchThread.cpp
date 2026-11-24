#include "stdafx.h"
#include <wininet.h>
#include <shellapi.h>
#include <algorithm>
#include <climits>
#include "Patcher/DnPatchThread.h"
#include "Patcher/DnPatchInfo.h"
#include "Common/LogWnd.h"
#include "Common/MD5Checksum.h"
#include "EtFileSystem/EtFileSystem.h"

#pragma comment(lib, "wininet.lib")

namespace
{
const DWORD kMaxPakSizeBytes = 0x20000000; // 512 MB cap (DEFAULT_PACKING_FILE_SIZE)
const TCHAR* const kUserAgent = _T("DNLauncher");
const int kRetryMaxCount = 3;

std::string TrimCopyA(const char* szText)
{
    if (szText == NULL) return std::string();
    std::string s(szText);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
    {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t'))
    {
        ++start;
    }
    return s.substr(start);
}

void NormalizeSlashesForFsA(std::string& s)
{
    while (!s.empty() && (s[0] == '\\' || s[0] == '/'))
    {
        s.erase(s.begin());
    }
    std::replace(s.begin(), s.end(), '/', '\\');
}

bool HasParentTraversalA(const std::string& relPath)
{
    if (relPath.empty())
    {
        return true;
    }
    if (relPath.find(':') != std::string::npos)
    {
        return true;
    }
    size_t pos = 0;
    while (pos <= relPath.size())
    {
        size_t sep = relPath.find('\\', pos);
        std::string part = (sep == std::string::npos) ? relPath.substr(pos) : relPath.substr(pos, sep - pos);
        if (part == "..")
        {
            return true;
        }
        if (sep == std::string::npos)
        {
            break;
        }
        pos = sep + 1;
    }
    return false;
}
} // namespace

CDnPatchDownloadThread::CDnPatchDownloadThread()
    : m_hNotifyWnd(NULL)
    , m_nPatchState(PATCH_STATE_NONE)
    , m_bStop(FALSE)
    , m_bRequireMd5(true)
    , m_hActiveSession(NULL)
    , m_hActiveUrl(NULL)
{
}

CDnPatchDownloadThread::~CDnPatchDownloadThread()
{
    CloseActiveHttpHandles();
    CloseResourcePaks();
}

void CDnPatchDownloadThread::SetNotifyHwnd(HWND hWnd)
{
    m_hNotifyWnd = hWnd;
}

void CDnPatchDownloadThread::SetActiveHttpHandles(HINTERNET hSession, HINTERNET hUrl)
{
    ScopeLock<CSyncLock> lock(m_csHttp);
    m_hActiveSession = hSession;
    m_hActiveUrl = hUrl;
}

void CDnPatchDownloadThread::CloseActiveHttpHandles()
{
    HINTERNET hUrl = NULL;
    HINTERNET hSession = NULL;
    {
        ScopeLock<CSyncLock> lock(m_csHttp);
        hUrl = m_hActiveUrl;
        hSession = m_hActiveSession;
        m_hActiveUrl = NULL;
        m_hActiveSession = NULL;
    }
    if (hUrl != NULL)
    {
        ::InternetCloseHandle(hUrl);
    }
    if (hSession != NULL)
    {
        ::InternetCloseHandle(hSession);
    }
}

void CDnPatchDownloadThread::RequestStop()
{
    ::InterlockedExchange(&m_bStop, TRUE);
    CloseActiveHttpHandles();
}

void CDnPatchDownloadThread::GetProgress(SPatchProgressInfo& outInfo) const
{
    ScopeLock<CSyncLock> lock(const_cast<CSyncLock&>(m_csProgress));
    outInfo = m_Progress;
}

void CDnPatchDownloadThread::PostStatus(EPatchStatusState state)
{
    m_nPatchState = static_cast<int>(state);
    if (m_hNotifyWnd != NULL && ::IsWindow(m_hNotifyWnd))
    {
        ::PostMessage(m_hNotifyWnd, WM_PATCH_STATUS, static_cast<WPARAM>(state), 0);
    }
}

void CDnPatchDownloadThread::ResetProgress(LONGLONG nCurrent, LONGLONG nTotal)
{
    ScopeLock<CSyncLock> lock(m_csProgress);
    m_Progress.nCurrentBytes = nCurrent;
    m_Progress.nTotalBytes = nTotal;
    m_Progress.fDownloadSpeedBytesPerSec = 0.0f;
}

CStringA CDnPatchDownloadThread::ToAnsi(const CString& str)
{
    return CStringA(CT2A(str));
}

void CDnPatchDownloadThread::EnsureParentDirectoriesA(const char* szFilePath)
{
    if (szFilePath == NULL) return;
    std::string path(szFilePath);
    for (size_t i = 0; i < path.size(); ++i)
    {
        if (path[i] == '\\' || path[i] == '/')
        {
            std::string dir = path.substr(0, i);
            if (!dir.empty() && dir.back() != ':')
            {
                ::CreateDirectoryA(dir.c_str(), NULL);
            }
        }
    }
}

bool CDnPatchDownloadThread::DeleteDirectoryRecursiveA(const char* szDirPath)
{
    if (szDirPath == NULL || szDirPath[0] == '\0')
    {
        return false;
    }

    DWORD dwAttr = ::GetFileAttributesA(szDirPath);
    if (dwAttr == INVALID_FILE_ATTRIBUTES)
    {
        return true;
    }
    if ((dwAttr & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        if (dwAttr & FILE_ATTRIBUTE_READONLY)
        {
            ::SetFileAttributesA(szDirPath, dwAttr & ~FILE_ATTRIBUTE_READONLY);
        }
        return ::DeleteFileA(szDirPath) != FALSE;
    }

    std::string pattern = std::string(szDirPath) + "\\*";
    WIN32_FIND_DATAA fd = {};
    HANDLE hFind = ::FindFirstFileA(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0)
            {
                continue;
            }
            std::string child = std::string(szDirPath) + "\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                DeleteDirectoryRecursiveA(child.c_str());
            }
            else
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
                {
                    ::SetFileAttributesA(child.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
                }
                ::DeleteFileA(child.c_str());
            }
        } while (::FindNextFileA(hFind, &fd));
        ::FindClose(hFind);
    }

    if (dwAttr & FILE_ATTRIBUTE_READONLY)
    {
        ::SetFileAttributesA(szDirPath, dwAttr & ~FILE_ATTRIBUTE_READONLY);
    }
    return ::RemoveDirectoryA(szDirPath) != FALSE;
}

bool CDnPatchDownloadThread::WaitForFileRemove(const TCHAR* szFilePath, int nRetries)
{
    DWORD dwAttr = ::GetFileAttributes(szFilePath);
    if (dwAttr == INVALID_FILE_ATTRIBUTES)
    {
        return true;
    }
    for (int i = 0; i < nRetries; ++i)
    {
        dwAttr = ::GetFileAttributes(szFilePath);
        if (dwAttr == INVALID_FILE_ATTRIBUTES)
        {
            return true;
        }
        if (dwAttr & FILE_ATTRIBUTE_READONLY)
        {
            ::SetFileAttributes(szFilePath, dwAttr & ~FILE_ATTRIBUTE_READONLY);
        }
        if (::DeleteFile(szFilePath))
        {
            return true;
        }
        ::Sleep(100);
    }
    return ::GetFileAttributes(szFilePath) == INVALID_FILE_ATTRIBUTES;
}

void CDnPatchDownloadThread::Run()
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Start!"));
    if (m_hNotifyWnd == NULL)
    {
        return;
    }

    ::InterlockedExchange(&m_bStop, FALSE);
    const int result = BeginPatch();

    switch (result)
    {
    case BEGIN_FAILED:
        LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch Failed!"));
        PostStatus(PATCH_STATE_FAILED);
        break;
    case BEGIN_SUCCESS:
        LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Success!"));
        PostStatus(PATCH_STATE_COMPLETE);
        break;
    case BEGIN_LAUNCHER_PATCHED:
    {
        LogWnd::Log(LogWnd::LogLevel::Info, _T("Launcher Restart because Launcher Patched."));
        CDnPatchInfo& info = CDnPatchInfo::GetInstance();
        CString exePath = info.m_strClientPath + _T("\\DnLauncher.exe");
        HANDLE hExe = ::CreateFile(exePath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        bool isPeExecutable = false;
        if (hExe != INVALID_HANDLE_VALUE)
        {
            char mz[2] = {};
            DWORD dwRead = 0;
            if (::ReadFile(hExe, mz, 2, &dwRead, NULL) && dwRead == 2 && mz[0] == 'M' && mz[1] == 'Z')
            {
                isPeExecutable = true;
            }
            ::CloseHandle(hExe);
        }
        if (isPeExecutable)
        {
            // Release single-instance mutex BEFORE spawning replacement launcher
            info.ReleaseInstanceMutex();
            const TCHAR* szArgs = info.m_strOriginalCmdLine.IsEmpty()
                ? NULL
                : static_cast<const TCHAR*>(info.m_strOriginalCmdLine);
            ::ShellExecute(m_hNotifyWnd, NULL, exePath, szArgs, info.m_strClientPath, SW_SHOWNORMAL);
        }
        PostStatus(PATCH_STATE_LAUNCHER_RESTARTING);
        break;
    }
    case BEGIN_FULL_VERSION_ERR:
        LogWnd::Log(LogWnd::LogLevel::Error, _T("ProcessFullVersionPatch"));
        PostStatus(PATCH_STATE_VERSION_FAILED);
        break;
    case BEGIN_TERMINATED:
        LogWnd::Log(LogWnd::LogLevel::Warning, _T("Patch Terminate!"));
        PostStatus(PATCH_STATE_TERMINATED);
        break;
    default:
        break;
    }
}

int CDnPatchDownloadThread::BeginPatch()
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("BeginPatch - Start"));
    PostStatus(PATCH_STATE_CONNECTING);

    CDnPatchInfo& info = CDnPatchInfo::GetInstance();
    const int clientVer = info.m_nClientVersion;
    const int serverVer = info.m_nServerVersion;
    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Check Version (Client Ver:%d, Server Ver:%d)"), clientVer, serverVer);

    if (clientVer == -1 || serverVer == -1)
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("Version Check Failed Run Fullpatch Process"));
        return BEGIN_FULL_VERSION_ERR;
    }

    if (clientVer == serverVer)
    {
        return BEGIN_SUCCESS;
    }
    if (clientVer > serverVer)
    {
        return BEGIN_FULL_VERSION_ERR;
    }

    const int totalSteps = serverVer - clientVer;
    int finalResult = BEGIN_SUCCESS;

    for (int ver = clientVer + 1; ver <= serverVer; ++ver)
    {
        if (m_bStop)
        {
            return BEGIN_TERMINATED;
        }

        {
            ScopeLock<CSyncLock> lock(m_csProgress);
            m_Progress.nCurrentBytes = 0;
            m_Progress.nTotalBytes = 100;
            m_Progress.nDownloadFileSizeBytes = 0;
            m_Progress.nCurrentPatchIndex = ver - clientVer;
            m_Progress.nCurrentVersion = ver;
            m_Progress.nTotalPatchCount = totalSteps;
            m_Progress.fDownloadSpeedBytesPerSec = 0.0f;
        }

        // Rollback patch support: skip versions listed in PatchInfoServer.cfg SkipNum
        if (std::find(info.m_vecSkipVersion.begin(), info.m_vecSkipVersion.end(), ver) != info.m_vecSkipVersion.end())
        {
            const int gap = serverVer - ver;
            const int skipTargetVer = (gap >= 1) ? (ver + 1) : ver;
            LogWnd::Log(LogWnd::LogLevel::Info, _T("Skipping rolled-back patch version %d -> %d"), ver, skipTargetVer);
            if (!info.SaveVersionFile(skipTargetVer, info.m_nModuleVersion))
            {
                return BEGIN_FAILED;
            }
            PostStatus(PATCH_STATE_STEP_DONE);
            if (gap >= 1)
            {
                ++ver;
            }
            continue;
        }

        PostStatus(PATCH_STATE_DOWNLOADING);
        bool downloaded = false;
        for (int attempt = 0; attempt < kRetryMaxCount; ++attempt)
        {
            if (m_bStop)
            {
                return BEGIN_TERMINATED;
            }
            if (DownloadPatch(ver))
            {
                downloaded = true;
                break;
            }
            if (m_bStop)
            {
                return BEGIN_TERMINATED;
            }
            if (attempt + 1 < kRetryMaxCount)
            {
                PostStatus(PATCH_STATE_DOWNLOADING);
            }
        }

        if (!downloaded)
        {
            if (ver != serverVer)
            {
                // If an older patch is missing on server while latest exists, signal full-version error
                CString latestTxtUrl;
                latestTxtUrl.Format(_T("%s%08d/Patch%08d.txt"),
                    static_cast<const TCHAR*>(info.m_strPatchUrl), serverVer, serverVer);
                const CString probeTmp = info.m_strClientPath + _T("\\DownTest.tmp");
                if (DownloadFileDirect(latestTxtUrl, probeTmp))
                {
                    WaitForFileRemove(probeTmp);
                    LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch Version too Old Run Fullpatch Process"));
                    return BEGIN_FULL_VERSION_ERR;
                }
            }
            LogWnd::Log(LogWnd::LogLevel::Error, _T("%d Version Patch Download Failed!"), ver);
            PostStatus(PATCH_STATE_DOWNLOAD_FAILED);
            return BEGIN_FAILED;
        }

        if (m_bStop)
        {
            return BEGIN_TERMINATED;
        }

        ResetProgress(0, 100);
        PostStatus(PATCH_STATE_APPLYING);

        const int applyRes = ApplyPakPatch(ver);

        CString pakPath, txtPath;
        pakPath.Format(_T("%s\\Patch%08d.pak"), static_cast<const TCHAR*>(info.m_strClientPath), ver);
        txtPath.Format(_T("%s\\Patch%08d.txt"), static_cast<const TCHAR*>(info.m_strClientPath), ver);

        if (applyRes == 4) // interrupted
        {
            return BEGIN_TERMINATED;
        }

        // Remove patch txt file immediately after apply attempt
        WaitForFileRemove(txtPath);

        if (applyRes != 1 && applyRes != 2)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("%d Version Patch Apply Failed!"), ver);
            PostStatus(PATCH_STATE_APPLY_FAILED);
            return BEGIN_FULL_VERSION_ERR;
        }

        // Remove downloaded patch pak only on successful apply
        WaitForFileRemove(pakPath);

        LogWnd::Log(LogWnd::LogLevel::Info, _T("%d Version Patch Apply Success!"), ver);
        if (!info.SaveVersionFile(ver, info.m_nModuleVersion))
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("%d Version SaveVersionFile Failed!"), ver);
            return BEGIN_FAILED;
        }
        PostStatus(PATCH_STATE_STEP_DONE);

        if (applyRes == 2)
        {
            finalResult = BEGIN_LAUNCHER_PATCHED;
            break;
        }
    }

    LogWnd::Log(LogWnd::LogLevel::Info, _T("BeginPatch - End"));
    return finalResult;
}

bool CDnPatchDownloadThread::DownloadPatch(int nPatchVersion)
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Step 1 - DownloadPatch Start"));
    CDnPatchInfo& info = CDnPatchInfo::GetInstance();

    CString folderUrl;
    folderUrl.Format(_T("%s%08d/"), static_cast<const TCHAR*>(info.m_strPatchUrl), nPatchVersion);

    CString pakFileName, txtFileName;
    pakFileName.Format(_T("Patch%08d.pak"), nPatchVersion);
    txtFileName.Format(_T("Patch%08d.txt"), nPatchVersion);

    const CString pakUrl = folderUrl + pakFileName;
    const CString txtUrl = folderUrl + txtFileName;
    const CString localPak = info.m_strClientPath + _T("\\") + pakFileName;
    const CString localTxt = info.m_strClientPath + _T("\\") + txtFileName;

    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch PackFile Download Start [%s]"), static_cast<const TCHAR*>(pakUrl));
    if (!URLDownload(pakUrl, localPak))
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("PackFile Download Failed!"));
        return false;
    }

    if (m_bStop)
    {
        return false;
    }

    // PatchXXXXXXXX.txt has no .md5 sidecar and may be 0 bytes
    LogWnd::Log(LogWnd::LogLevel::Info, _T("Download txt File"));
    if (!DownloadFileDirect(txtUrl, localTxt))
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("Download txt File Failed!"));
        return false;
    }

    LogWnd::Log(LogWnd::LogLevel::Info, _T("Download txt File Success"));
    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Step 1 - DownloadPatch End"));
    return true;
}

bool CDnPatchDownloadThread::DownloadFileDirect(const CString& strUrl, const CString& strDestPath)
{
    if (m_bStop || strUrl.IsEmpty() || strDestPath.IsEmpty())
    {
        return false;
    }

    HINTERNET hSession = ::InternetOpen(kUserAgent, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (hSession == NULL)
    {
        return false;
    }

    const DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_DONT_CACHE |
                        INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE;
    const TCHAR* szHeaders = _T("Cache-Control: no-cache\r\nPragma: no-cache\r\n");
    HINTERNET hUrl = ::InternetOpenUrl(hSession, strUrl, szHeaders, static_cast<DWORD>(_tcslen(szHeaders)), flags, 0);
    if (hUrl == NULL)
    {
        ::InternetCloseHandle(hSession);
        return false;
    }

    SetActiveHttpHandles(hSession, hUrl);

    DWORD dwStatus = 0;
    DWORD dwStatusLen = sizeof(dwStatus);
    if (!::HttpQueryInfo(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusLen, NULL) ||
        dwStatus < 200 || dwStatus >= 300)
    {
        SetActiveHttpHandles(NULL, NULL);
        ::InternetCloseHandle(hUrl);
        ::InternetCloseHandle(hSession);
        return false;
    }

    const CString tmpPath = strDestPath + _T(".tmp");
    HANDLE hOut = ::CreateFile(tmpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hOut == INVALID_HANDLE_VALUE)
    {
        SetActiveHttpHandles(NULL, NULL);
        ::InternetCloseHandle(hUrl);
        ::InternetCloseHandle(hSession);
        return false;
    }

    char ioBuf[8192];
    bool ioError = false;
    while (!m_bStop)
    {
        DWORD dwRead = 0;
        if (!::InternetReadFile(hUrl, ioBuf, sizeof(ioBuf), &dwRead))
        {
            ioError = true;
            break;
        }
        if (dwRead == 0)
        {
            break;
        }
        DWORD dwWritten = 0;
        if (!::WriteFile(hOut, ioBuf, dwRead, &dwWritten, NULL) || dwWritten != dwRead)
        {
            ioError = true;
            break;
        }
    }

    ::CloseHandle(hOut);
    SetActiveHttpHandles(NULL, NULL);
    ::InternetCloseHandle(hUrl);
    ::InternetCloseHandle(hSession);

    if (m_bStop || ioError)
    {
        WaitForFileRemove(tmpPath);
        return false;
    }

    WaitForFileRemove(strDestPath);
    if (!::MoveFileEx(tmpPath, strDestPath, MOVEFILE_REPLACE_EXISTING))
    {
        WaitForFileRemove(tmpPath);
        return false;
    }

    return true;
}

bool CDnPatchDownloadThread::QueryRemoteFileSize(HINTERNET hSession, const CString& strUrl, LONGLONG& nOutSize)
{
    nOutSize = -1;
    if (m_bStop)
    {
        return false;
    }

    const DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_DONT_CACHE |
                        INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE;
    const TCHAR* szHeaders = _T("Cache-Control: no-cache\r\nPragma: no-cache\r\n");
    HINTERNET hUrl = ::InternetOpenUrl(hSession, strUrl, szHeaders, static_cast<DWORD>(_tcslen(szHeaders)), flags, 0);
    if (hUrl == NULL)
    {
        return false;
    }

    SetActiveHttpHandles(hSession, hUrl);

    DWORD dwStatus = 0;
    DWORD dwStatusLen = sizeof(dwStatus);
    if (!::HttpQueryInfo(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusLen, NULL) ||
        dwStatus < 200 || dwStatus >= 300)
    {
        SetActiveHttpHandles(hSession, NULL);
        ::InternetCloseHandle(hUrl);
        return false;
    }

    TCHAR szLenBuf[64] = {};
    DWORD dwBufLen = sizeof(szLenBuf);
    if (::HttpQueryInfo(hUrl, HTTP_QUERY_CONTENT_LENGTH, szLenBuf, &dwBufLen, NULL))
    {
        nOutSize = _ttoi64(szLenBuf);
    }

    SetActiveHttpHandles(hSession, NULL);
    ::InternetCloseHandle(hUrl);
    return !m_bStop;
}

bool CDnPatchDownloadThread::FetchMd5Digest(const CString& strMd5Url, CString& strOutHex)
{
    strOutHex.Empty();
    if (m_bStop)
    {
        return false;
    }

    HINTERNET hSession = ::InternetOpen(kUserAgent, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (hSession == NULL)
    {
        return false;
    }

    const DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_DONT_CACHE |
                        INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE;
    HINTERNET hUrl = ::InternetOpenUrl(hSession, strMd5Url, NULL, 0, flags, 0);
    if (hUrl == NULL)
    {
        ::InternetCloseHandle(hSession);
        return false;
    }

    SetActiveHttpHandles(hSession, hUrl);

    DWORD dwStatus = 0;
    DWORD dwStatusLen = sizeof(dwStatus);
    if (!::HttpQueryInfo(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusLen, NULL) ||
        dwStatus < 200 || dwStatus >= 300)
    {
        SetActiveHttpHandles(NULL, NULL);
        ::InternetCloseHandle(hUrl);
        ::InternetCloseHandle(hSession);
        return false;
    }

    char buf[256] = {};
    DWORD dwRead = 0;
    std::string raw;
    while (!m_bStop && ::InternetReadFile(hUrl, buf, sizeof(buf) - 1, &dwRead) && dwRead > 0)
    {
        raw.append(buf, dwRead);
        if (raw.size() >= 256) break;
    }

    SetActiveHttpHandles(NULL, NULL);
    ::InternetCloseHandle(hUrl);
    ::InternetCloseHandle(hSession);

    if (m_bStop)
    {
        return false;
    }

    // Extract leading 32 hex chars (handles both raw digest and "<md5>  <filename>")
    std::string trimmed = TrimCopyA(raw.c_str());
    size_t sp = trimmed.find_first_of(" \t\r\n");
    if (sp != std::string::npos)
    {
        trimmed = trimmed.substr(0, sp);
    }
    if (trimmed.size() != 32)
    {
        return false;
    }

    strOutHex = CString(trimmed.c_str());
    return true;
}

bool CDnPatchDownloadThread::VerifyFileMd5(const CString& strUrl, const CString& strLocalFile)
{
    PostStatus(PATCH_STATE_MD5_CHECK);
    LogWnd::Log(LogWnd::LogLevel::Info, _T("MD5 Check Start"));

    CString expectedMd5;
    const CString md5UrlUpper = strUrl + _T(".MD5");
    const CString md5UrlLower = strUrl + _T(".md5");
    bool fetched = false;

    for (int attempt = 0; attempt < kRetryMaxCount && !m_bStop; ++attempt)
    {
        if (FetchMd5Digest(md5UrlUpper, expectedMd5) || FetchMd5Digest(md5UrlLower, expectedMd5))
        {
            fetched = true;
            break;
        }
    }

    if (!fetched)
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("MD5 Check File Download Failed!"));
        PostStatus(PATCH_STATE_MD5_CHECK_FAILED);
        return false;
    }

    CString actualMd5 = CMD5Checksum::GetMD5(strLocalFile);
    if (actualMd5.CompareNoCase(expectedMd5) != 0)
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("MD5 Check Failed!"));
        PostStatus(PATCH_STATE_MD5_CHECK_FAILED);
        return false;
    }

    LogWnd::Log(LogWnd::LogLevel::Info, _T("MD5 Check Success"));
    return true;
}

bool CDnPatchDownloadThread::URLDownload(const CString& strUrl, const CString& strDestPath)
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("URLDownload Start"));
    if (m_bStop)
    {
        return false;
    }

    HINTERNET hSession = ::InternetOpen(kUserAgent, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (hSession == NULL)
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("Internet Session Open Failed!"));
        return false;
    }

    SetActiveHttpHandles(hSession, NULL);

    LONGLONG remoteTotal = -1;
    if (!QueryRemoteFileSize(hSession, strUrl, remoteTotal))
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("Download File Is Not Exist!"));
        SetActiveHttpHandles(NULL, NULL);
        ::InternetCloseHandle(hSession);
        return false;
    }

    const bool isPakDownload = (strDestPath.Right(4).CompareNoCase(_T(".pak")) == 0);
    if (isPakDownload && remoteTotal > 0)
    {
        ScopeLock<CSyncLock> lock(m_csProgress);
        m_Progress.nDownloadFileSizeBytes = remoteTotal;
        m_Progress.nTotalBytes = remoteTotal;
    }

    // Check if the completed destination file already exists (e.g. pre-downloaded by DnAutoUpdate.exe)
    HANDLE hDestExisting = ::CreateFile(strDestPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hDestExisting != INVALID_HANDLE_VALUE)
    {
        LARGE_INTEGER liDest = {};
        LONGLONG destBytes = -1;
        if (::GetFileSizeEx(hDestExisting, &liDest))
        {
            destBytes = liDest.QuadPart;
        }
        ::CloseHandle(hDestExisting);

        if (remoteTotal >= 0 && destBytes == remoteTotal)
        {
            SetActiveHttpHandles(NULL, NULL);
            ::InternetCloseHandle(hSession);

            if (!m_bRequireMd5 || VerifyFileMd5(strUrl, strDestPath))
            {
                ScopeLock<CSyncLock> lock(m_csProgress);
                m_Progress.nCurrentBytes = remoteTotal;
                m_Progress.nTotalBytes = (remoteTotal > 0) ? remoteTotal : 1;
                if (isPakDownload)
                {
                    m_Progress.nDownloadFileSizeBytes = remoteTotal;
                }
                LogWnd::Log(LogWnd::LogLevel::Info, _T("Already Exist Complete Download File!"));
                return true;
            }
            // Corrupt pre-existing file: remove and re-download
            WaitForFileRemove(strDestPath);
            hSession = ::InternetOpen(kUserAgent, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
            if (hSession == NULL)
            {
                return false;
            }
            SetActiveHttpHandles(hSession, NULL);
        }
        else
        {
            LogWnd::Log(LogWnd::LogLevel::Warning, _T("Already Exist Download File But Size Mismatch; Deleting!"));
            WaitForFileRemove(strDestPath);
        }
    }

    const CString tmpPath = strDestPath + _T(".tmp");
    LONGLONG existingBytes = 0;
    bool bTmpExists = false;

    HANDLE hExisting = ::CreateFile(tmpPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hExisting != INVALID_HANDLE_VALUE)
    {
        bTmpExists = true;
        LARGE_INTEGER li = {};
        if (::GetFileSizeEx(hExisting, &li))
        {
            existingBytes = li.QuadPart;
        }
        ::CloseHandle(hExisting);

        if (remoteTotal >= 0 && existingBytes > remoteTotal)
        {
            LogWnd::Log(LogWnd::LogLevel::Warning, _T("Already Exist Download Temp File But Delete Wrong File!"));
            WaitForFileRemove(tmpPath);
            existingBytes = 0;
            bTmpExists = false;
        }
        else if (remoteTotal >= 0 && existingBytes == remoteTotal)
        {
            LogWnd::Log(LogWnd::LogLevel::Info, _T("Already Exist Download Temp File!"));
        }
    }

    bool needTransfer = !bTmpExists || !(remoteTotal >= 0 && existingBytes == remoteTotal);
    if (needTransfer)
    {
        CString headers;
        if (existingBytes > 0)
        {
            headers.Format(_T("Range:bytes=%I64d-\r\nCache-Control:no-cache\r\nPragma:no-cache\r\n"), existingBytes);
        }
        else
        {
            headers = _T("Cache-Control:no-cache\r\nPragma:no-cache\r\n");
        }

        const DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_DONT_CACHE |
                            INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_PRAGMA_NOCACHE;
        HINTERNET hUrl = ::InternetOpenUrl(hSession, strUrl, headers, headers.GetLength(), flags, 0);
        if (hUrl == NULL)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Http Connection Open Failed!"));
            SetActiveHttpHandles(NULL, NULL);
            ::InternetCloseHandle(hSession);
            return false;
        }

        SetActiveHttpHandles(hSession, hUrl);

        DWORD dwStatus = 0;
        DWORD dwStatusLen = sizeof(dwStatus);
        if (!::HttpQueryInfo(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusLen, NULL) ||
            dwStatus < 200 || dwStatus >= 400)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Http Request Failed with status %lu!"), dwStatus);
            if (dwStatus == 416)
            {
                WaitForFileRemove(tmpPath);
            }
            SetActiveHttpHandles(NULL, NULL);
            ::InternetCloseHandle(hUrl);
            ::InternetCloseHandle(hSession);
            return false;
        }

        // If server ignored Range and sent full 200 response, overwrite from offset 0
        if (existingBytes > 0 && dwStatus == 200)
        {
            existingBytes = 0;
        }

        TCHAR szRemainLen[64] = {};
        DWORD dwRemainLen = sizeof(szRemainLen);
        LONGLONG totalExpected = remoteTotal;
        if (::HttpQueryInfo(hUrl, HTTP_QUERY_CONTENT_LENGTH, szRemainLen, &dwRemainLen, NULL))
        {
            LONGLONG partLen = _ttoi64(szRemainLen);
            if (partLen >= 0)
            {
                totalExpected = existingBytes + partLen;
            }
        }

        HANDLE hOut = ::CreateFile(
            tmpPath,
            GENERIC_WRITE,
            0,
            NULL,
            (existingBytes > 0) ? OPEN_EXISTING : CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            NULL);
        if (hOut == INVALID_HANDLE_VALUE)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Downloaded Temp File Open Failed!"));
            SetActiveHttpHandles(NULL, NULL);
            ::InternetCloseHandle(hUrl);
            ::InternetCloseHandle(hSession);
            return false;
        }

        if (existingBytes > 0)
        {
            LARGE_INTEGER liMove = {};
            liMove.QuadPart = existingBytes;
            ::SetFilePointerEx(hOut, liMove, NULL, FILE_BEGIN);
        }

        LONGLONG downloaded = existingBytes;
        const DWORD startTick = ::GetTickCount();
        char ioBuf[32768];

        {
            ScopeLock<CSyncLock> lock(m_csProgress);
            m_Progress.nCurrentBytes = downloaded;
            m_Progress.nTotalBytes = (totalExpected > 0) ? totalExpected : 0;
            if (isPakDownload && totalExpected > 0)
            {
                m_Progress.nDownloadFileSizeBytes = totalExpected;
            }
        }

        bool ioError = false;
        while (!m_bStop)
        {
            DWORD dwAvail = 0;
            if (!::InternetQueryDataAvailable(hUrl, &dwAvail, 0, 0))
            {
                LogWnd::Log(LogWnd::LogLevel::Error, _T("InternetQueryDataAvailable : data not available!"));
                ioError = true;
                break;
            }
            if (dwAvail == 0)
            {
                break;
            }

            DWORD toRead = min(dwAvail, static_cast<DWORD>(sizeof(ioBuf)));
            DWORD dwRead = 0;
            if (!::InternetReadFile(hUrl, ioBuf, toRead, &dwRead))
            {
                LogWnd::Log(LogWnd::LogLevel::Error, _T("InternetReadFile : reading file fail!"));
                ioError = true;
                break;
            }
            if (dwRead == 0)
            {
                break;
            }

            DWORD dwWritten = 0;
            if (!::WriteFile(hOut, ioBuf, dwRead, &dwWritten, NULL) || dwWritten != dwRead)
            {
                ioError = true;
                break;
            }

            downloaded += dwRead;
            DWORD nowTick = ::GetTickCount();
            float speed = 0.0f;
            if (nowTick > startTick)
            {
                const float secs = static_cast<float>(nowTick - startTick) / 1000.0f;
                if (secs > 0.0f)
                {
                    speed = static_cast<float>(downloaded - existingBytes) / secs;
                }
            }

            ScopeLock<CSyncLock> lock(m_csProgress);
            m_Progress.nCurrentBytes = downloaded;
            m_Progress.nTotalBytes = (totalExpected > 0) ? totalExpected : downloaded;
            if (isPakDownload && m_Progress.nTotalBytes > 0)
            {
                m_Progress.nDownloadFileSizeBytes = m_Progress.nTotalBytes;
            }
            m_Progress.fDownloadSpeedBytesPerSec = speed;
        }

        ::CloseHandle(hOut);
        SetActiveHttpHandles(NULL, NULL);
        ::InternetCloseHandle(hUrl);
        ::InternetCloseHandle(hSession);

        if (m_bStop || ioError)
        {
            return false;
        }

        LogWnd::Log(LogWnd::LogLevel::Info, _T("Download File Success"));
    }
    else
    {
        SetActiveHttpHandles(NULL, NULL);
        ::InternetCloseHandle(hSession);

        ScopeLock<CSyncLock> lock(m_csProgress);
        m_Progress.nCurrentBytes = remoteTotal;
        m_Progress.nTotalBytes = (remoteTotal > 0) ? remoteTotal : 1;
        if (isPakDownload && remoteTotal > 0)
        {
            m_Progress.nDownloadFileSizeBytes = remoteTotal;
        }
    }

    // MD5 Verification
    if (m_bRequireMd5)
    {
        if (!VerifyFileMd5(strUrl, tmpPath))
        {
            WaitForFileRemove(tmpPath);
            return false;
        }
    }

    WaitForFileRemove(strDestPath);
    if (!::MoveFileEx(tmpPath, strDestPath, MOVEFILE_REPLACE_EXISTING))
    {
        return false;
    }

    LogWnd::Log(LogWnd::LogLevel::Info, _T("URLDownload End"));
    return true;
}

bool CDnPatchDownloadThread::LoadPatchTxt(const CString& strTxtPath)
{
    m_vecDeleteList.clear();
    m_vecCopyList.clear();

    HANDLE hFile = ::CreateFile(strTxtPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("%s File Not Found"), static_cast<const TCHAR*>(strTxtPath));
        return false;
    }

    DWORD dwSize = ::GetFileSize(hFile, NULL);
    std::vector<char> buf(dwSize + 2, 0);
    DWORD dwRead = 0;
    if (dwSize > 0)
    {
        ::ReadFile(hFile, buf.data(), dwSize, &dwRead, NULL);
    }
    ::CloseHandle(hFile);

    std::string content(buf.data(), dwRead);
    size_t pos = 0;
    while (pos < content.size())
    {
        size_t eol = content.find_first_of("\r\n", pos);
        if (eol == std::string::npos)
        {
            eol = content.size();
        }

        std::string line = TrimCopyA(content.substr(pos, eol - pos).c_str());
        pos = eol + 1;
        if (line.empty()) continue;

        if (line.size() >= 2 && (line[0] == 'C' || line[0] == 'D') && (line[1] == ' ' || line[1] == '\t'))
        {
            std::string entry = TrimCopyA(line.c_str() + 2);
            if (!entry.empty())
            {
                if (line[0] == 'C')
                {
                    m_vecCopyList.push_back(entry);
                }
                else
                {
                    m_vecDeleteList.push_back(entry);
                }
            }
        }
        else
        {
            LogWnd::Log(LogWnd::LogLevel::Warning, _T("Invalid Patch Code in %s"), static_cast<const TCHAR*>(strTxtPath));
        }
    }

    return true;
}

bool CDnPatchDownloadThread::OpenResourcePaks()
{
    CloseResourcePaks();

    CDnPatchInfo& info = CDnPatchInfo::GetInstance();
    const CString pattern = info.m_strClientPath + _T("\\Resource*.pak");
    WIN32_FIND_DATA fd = {};
    HANDLE hFind = ::FindFirstFile(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE)
    {
        return true; // No pre-existing Resource*.pak yet; PatchList will create Resource00.pak
    }

    std::vector<CString> pakPaths;
    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            pakPaths.push_back(info.m_strClientPath + _T("\\") + fd.cFileName);
        }
    } while (::FindNextFile(hFind, &fd));
    ::FindClose(hFind);

    std::sort(pakPaths.begin(), pakPaths.end());

    for (size_t i = 0; i < pakPaths.size(); ++i)
    {
        if (m_bStop)
        {
            CloseResourcePaks();
            return false;
        }

        CEtPackingFile* pPak = new CEtPackingFile();
        CStringA pathA = ToAnsi(pakPaths[i]);
        bool opened = pPak->OpenFileSystem(pathA, false);
        if (!opened)
        {
            // Retry once on transient open failure
            opened = pPak->OpenFileSystem(pathA, false);
        }

        if (opened)
        {
            m_vecPackingFile.push_back(pPak);
        }
        else
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("%s Packing File System Open Failed!"), static_cast<const TCHAR*>(pakPaths[i]));
            delete pPak;
            CloseResourcePaks();
            return false;
        }
    }

    return true;
}

void CDnPatchDownloadThread::CloseResourcePaks()
{
    for (size_t i = 0; i < m_vecPackingFile.size(); ++i)
    {
        if (m_vecPackingFile[i] != NULL)
        {
            m_vecPackingFile[i]->CloseFileSystem();
            delete m_vecPackingFile[i];
            m_vecPackingFile[i] = NULL;
        }
    }
    m_vecPackingFile.clear();
}

bool CDnPatchDownloadThread::IsInCopyList(const char* szFileName) const
{
    if (szFileName == NULL) return false;
    std::string needle = szFileName;
    NormalizeSlashesForFsA(needle);

    for (size_t i = 0; i < m_vecCopyList.size(); ++i)
    {
        std::string item = m_vecCopyList[i];
        NormalizeSlashesForFsA(item);
        if (_stricmp(item.c_str(), needle.c_str()) == 0)
        {
            return true;
        }
    }
    return false;
}

int CDnPatchDownloadThread::FindSmallestWritablePakIndex()
{
    int nBestIndex = -1;
    DWORD dwMinSize = ULONG_MAX;

    for (size_t i = 0; i < m_vecPackingFile.size(); ++i)
    {
        CEtPackingFile* pPak = m_vecPackingFile[i];
        if (pPak == NULL) continue;
        DWORD dwPakSize = pPak->GetFileSystemSize();
        if (dwPakSize < dwMinSize && dwPakSize < kMaxPakSizeBytes)
        {
            dwMinSize = dwPakSize;
            nBestIndex = static_cast<int>(i);
        }
    }

    if (nBestIndex != -1)
    {
        return nBestIndex;
    }

    CDnPatchInfo& info = CDnPatchInfo::GetInstance();
    int index = static_cast<int>(m_vecPackingFile.size());
    CString pakPath;
    while (true)
    {
        pakPath.Format(_T("%s\\Resource%02d.pak"), static_cast<const TCHAR*>(info.m_strClientPath), index);
        if (::GetFileAttributes(pakPath) == INVALID_FILE_ATTRIBUTES)
        {
            break;
        }
        ++index;
    }

    CEtPackingFile* pNewPak = new CEtPackingFile();
    CStringA pathA = ToAnsi(pakPath);
    if (!pNewPak->NewFileSystem(pathA))
    {
        delete pNewPak;
        return -1;
    }
    m_vecPackingFile.push_back(pNewPak);
    return static_cast<int>(m_vecPackingFile.size()) - 1;
}

bool CDnPatchDownloadThread::ApplyDeleteList(int& nCurCount, int nTotalCount)
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("ApplyDeleteList"));
    CDnPatchInfo& info = CDnPatchInfo::GetInstance();
    const CStringA clientDirA = ToAnsi(info.m_strClientPath);

    for (size_t i = 0; i < m_vecDeleteList.size(); ++i)
    {
        if (m_bStop) return false;

        const char* name = m_vecDeleteList[i].c_str();
        LogWnd::Log(LogWnd::LogLevel::Info, _T("Delete File Name: [%S]"), name);

        bool removedFromPak = false;
        for (size_t p = 0; p < m_vecPackingFile.size(); ++p)
        {
            if (m_vecPackingFile[p]->FindFile(name) != -1)
            {
                if (!m_vecPackingFile[p]->Remove(name))
                {
                    LogWnd::Log(LogWnd::LogLevel::Error, _T("Remove File Failed!"));
                    return false;
                }
                removedFromPak = true;
            }
        }

        if (!removedFromPak)
        {
            // Delete loose files or directories on disk
            std::string fsRel = m_vecDeleteList[i];
            NormalizeSlashesForFsA(fsRel);
            if (!HasParentTraversalA(fsRel))
            {
                std::string fullPathA = std::string(clientDirA.GetString()) + "\\" + fsRel;
                DWORD dwAttr = ::GetFileAttributesA(fullPathA.c_str());
                if (dwAttr != INVALID_FILE_ATTRIBUTES)
                {
                    if (dwAttr & FILE_ATTRIBUTE_DIRECTORY)
                    {
                        DeleteDirectoryRecursiveA(fullPathA.c_str());
                    }
                    else
                    {
                        if (dwAttr & FILE_ATTRIBUTE_READONLY)
                        {
                            ::SetFileAttributesA(fullPathA.c_str(), dwAttr & ~FILE_ATTRIBUTE_READONLY);
                        }
                        ::DeleteFileA(fullPathA.c_str());
                    }
                }
            }
        }

        ++nCurCount;
        ScopeLock<CSyncLock> lock(m_csProgress);
        m_Progress.nCurrentBytes = nCurCount;
        m_Progress.nTotalBytes = (nTotalCount > 0) ? nTotalCount : 1;
    }
    return true;
}

bool CDnPatchDownloadThread::ApplyPatchList(CEtPackingFile& patchPak, int& nCurCount, int nTotalCount)
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("ApplyPatchList"));

    std::vector<SReservedPatchEntry> vecReserved;
    const int fileCount = patchPak.GetFileCount();

    for (int i = 0; i < fileCount; ++i)
    {
        if (m_bStop) return false;

        const SPackingFileInfo* pInfo = patchPak.GetFileInfo(i);
        if (pInfo == NULL || pInfo->dwCompressSize == 0) continue;
        if (IsInCopyList(pInfo->szFileName)) continue;

        if (pInfo->dwOriginalSize == 0)
        {
            ++nCurCount;
            ScopeLock<CSyncLock> lock(m_csProgress);
            m_Progress.nCurrentBytes = nCurCount;
            m_Progress.nTotalBytes = (nTotalCount > 0) ? nTotalCount : 1;
            continue;
        }

        LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch File Name: [%S]"), pInfo->szFileName);

        bool bPatched = false;

        // 1. Check if file already exists in any open Resource*.pak
        int nFirstPak = -1;
        int nFirstSlot = -1;
        for (size_t p = 0; p < m_vecPackingFile.size(); ++p)
        {
            int nFound = m_vecPackingFile[p]->FindFile(pInfo->szFileName);
            if (nFound != -1)
            {
                if (nFirstPak == -1)
                {
                    nFirstPak = static_cast<int>(p);
                    nFirstSlot = nFound;
                }
                else
                {
                    // Remove any duplicate copies from subsequent paks
                    m_vecPackingFile[p]->RemoveFileInfo(nFound);
                }
            }
        }

        if (nFirstPak != -1)
        {
            CEtPackingFile* pExistingPak = m_vecPackingFile[static_cast<size_t>(nFirstPak)];
            const SPackingFileInfo* pFindInfo = pExistingPak->GetFileInfo(nFirstSlot);
            const bool bFitsExistingSlot = (pFindInfo != NULL && pFindInfo->dwAllocSize >= pInfo->dwCompressSize);

            // Free old slot first
            pExistingPak->RemoveFileInfo(nFirstSlot);

            if (bFitsExistingSlot)
            {
                int nEmptySlot = pExistingPak->FindSuitableEmptySpace(pInfo->dwCompressSize);
                if (nEmptySlot != -1)
                {
                    CEtFileHandle* pHandle = patchPak.OpenOnlyCompressFile(pInfo->szFileName);
                    if (pHandle == NULL)
                    {
                        LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch OpenOnlyCompressFile Failed!"));
                        return false;
                    }
                    bool ok = pExistingPak->PatchFileIndex(pHandle, nEmptySlot, true);
                    delete pHandle;
                    if (!ok)
                    {
                        LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch File Failed!"));
                        return false;
                    }
                    bPatched = true;
                }
                else if (pExistingPak->GetFileSystemSize() < kMaxPakSizeBytes)
                {
                    int nReserveSlot = pExistingPak->ReservePatchFile(pInfo);
                    if (nReserveSlot >= 0)
                    {
                        SReservedPatchEntry entry = { static_cast<size_t>(nFirstPak), i, nReserveSlot };
                        vecReserved.push_back(entry);
                        bPatched = true;
                    }
                }
            }
        }

        // 2. Try suitable empty space across all open paks
        if (!bPatched)
        {
            for (size_t p = 0; p < m_vecPackingFile.size(); ++p)
            {
                int nEmptySlot = m_vecPackingFile[p]->FindSuitableEmptySpace(pInfo->dwCompressSize);
                if (nEmptySlot != -1)
                {
                    CEtFileHandle* pHandle = patchPak.OpenOnlyCompressFile(pInfo->szFileName);
                    if (pHandle == NULL)
                    {
                        LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch OpenOnlyCompressFile Failed!"));
                        return false;
                    }
                    bool ok = m_vecPackingFile[p]->PatchFileIndex(pHandle, nEmptySlot, true);
                    delete pHandle;
                    if (!ok)
                    {
                        LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch File Failed!"));
                        return false;
                    }
                    bPatched = true;
                    break;
                }
            }
        }

        // 3. Reserve space at the end of the smallest pak < 512MB
        if (!bPatched)
        {
            int nBestPak = FindSmallestWritablePakIndex();
            if (nBestPak < 0)
            {
                LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch File Failed: no writable pak!"));
                return false;
            }

            int nReserveSlot = m_vecPackingFile[static_cast<size_t>(nBestPak)]->ReservePatchFile(pInfo);
            if (nReserveSlot < 0)
            {
                LogWnd::Log(LogWnd::LogLevel::Error, _T("ReservePatchFile Failed!"));
                return false;
            }

            SReservedPatchEntry entry = { static_cast<size_t>(nBestPak), i, nReserveSlot };
            vecReserved.push_back(entry);
        }
        else
        {
            // Immediate in-place patch succeeded (not queued in vecReserved)
            if (vecReserved.empty() || vecReserved.back().nPatchFileIndex != i)
            {
                ++nCurCount;
                ScopeLock<CSyncLock> lock(m_csProgress);
                m_Progress.nCurrentBytes = nCurCount;
                m_Progress.nTotalBytes = (nTotalCount > 0) ? nTotalCount : 1;
            }
        }
    }

    // Phase 2a: Flush reserved file tables & headers to disk
    for (size_t p = 0; p < m_vecPackingFile.size(); ++p)
    {
        if (!m_vecPackingFile[p]->WriteReserveFileInfo())
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("WriteReserveFileInfo Failed!"));
            return false;
        }
    }

    // Phase 2b: Write compressed payloads for all reserved slots
    for (size_t r = 0; r < vecReserved.size(); ++r)
    {
        if (m_bStop) return false;

        const SReservedPatchEntry& entry = vecReserved[r];
        const SPackingFileInfo* pInfo = patchPak.GetFileInfo(entry.nPatchFileIndex);
        if (pInfo == NULL)
        {
            return false;
        }

        CEtFileHandle* pHandle = patchPak.OpenOnlyCompressFile(pInfo->szFileName);
        if (pHandle == NULL)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Reserve File OpenOnlyCompressFile Failed!"));
            return false;
        }

        bool ok = m_vecPackingFile[entry.nPakIndex]->PatchFileIndex(pHandle, entry.nReservedSlot, false);
        delete pHandle;
        if (!ok)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Patch File Failed!"));
            return false;
        }

        ++nCurCount;
        ScopeLock<CSyncLock> lock(m_csProgress);
        m_Progress.nCurrentBytes = nCurCount;
        m_Progress.nTotalBytes = (nTotalCount > 0) ? nTotalCount : 1;
    }

    return true;
}

int CDnPatchDownloadThread::ApplyCopyList(CEtPackingFile& patchPak, int& nCurCount, int nTotalCount)
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("ApplyCopyList"));
    CDnPatchInfo& info = CDnPatchInfo::GetInstance();
    bool bLauncherPatched = false;
    const CStringA clientDirA = ToAnsi(info.m_strClientPath);

    for (size_t i = 0; i < m_vecCopyList.size(); ++i)
    {
        if (m_bStop) return 4;

        std::string relName = m_vecCopyList[i];
        LogWnd::Log(LogWnd::LogLevel::Info, _T("Copy File Name: [%S]"), relName.c_str());

        std::string fsRel = relName;
        NormalizeSlashesForFsA(fsRel);
        if (HasParentTraversalA(fsRel))
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Invalid copy path rejected: [%S]"), relName.c_str());
            return 0;
        }

        CEtFileHandle* pHandle = patchPak.OpenFile(relName.c_str(), false);
        if (pHandle == NULL && fsRel != relName)
        {
            pHandle = patchPak.OpenFile(fsRel.c_str(), false);
        }
        if (pHandle == NULL)
        {
            std::string withSlash = "\\" + fsRel;
            pHandle = patchPak.OpenFile(withSlash.c_str(), false);
        }
        if (pHandle == NULL)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("%S File Copy Failed!"), relName.c_str());
            return 0;
        }

        bool bMovedLauncher = false;
        const CString curExe = info.m_strClientPath + _T("\\DnLauncher.exe");
        const CString tmpExe = info.m_strClientPath + _T("\\dnlauncher.tmp");

        if (_stricmp(fsRel.c_str(), "DnLauncher.exe") == 0)
        {
            LogWnd::Log(LogWnd::LogLevel::Info, _T("Apply Launcher Patch"));
            WaitForFileRemove(tmpExe);
            if (::GetFileAttributes(curExe) != INVALID_FILE_ATTRIBUTES)
            {
                if (!::MoveFile(curExe, tmpExe))
                {
                    LogWnd::Log(LogWnd::LogLevel::Error, _T("Launcher Patch Failed!"));
                    delete pHandle;
                    return 0;
                }
                bMovedLauncher = true;
            }
            bLauncherPatched = true;
        }

        std::string destPathA = std::string(clientDirA.GetString()) + "\\" + fsRel;
        EnsureParentDirectoriesA(destPathA.c_str());

        const bool exported = pHandle->ExportFile(destPathA.c_str());
        delete pHandle;
        if (!exported)
        {
            if (bMovedLauncher)
            {
                // Restore original launcher exe so we never leave the user without DnLauncher.exe
                ::MoveFile(tmpExe, curExe);
            }
            LogWnd::Log(LogWnd::LogLevel::Error, _T("%S File Copy Failed! (%lu)"), fsRel.c_str(), ::GetLastError());
            return 0;
        }

        ++nCurCount;
        ScopeLock<CSyncLock> lock(m_csProgress);
        m_Progress.nCurrentBytes = nCurCount;
        m_Progress.nTotalBytes = (nTotalCount > 0) ? nTotalCount : 1;
    }

    return bLauncherPatched ? 2 : 1;
}

int CDnPatchDownloadThread::ApplyPakPatch(int nPatchVersion)
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Step 2 - PreApplyPakPatch Start"));

    CDnPatchInfo& info = CDnPatchInfo::GetInstance();
    CString pakPath, txtPath;
    pakPath.Format(_T("%s\\Patch%08d.pak"), static_cast<const TCHAR*>(info.m_strClientPath), nPatchVersion);
    txtPath.Format(_T("%s\\Patch%08d.txt"), static_cast<const TCHAR*>(info.m_strClientPath), nPatchVersion);

    if (!LoadPatchTxt(txtPath))
    {
        return 0;
    }

    CEtPackingFile patchPak;
    CStringA pakPathA = ToAnsi(pakPath);
    if (!patchPak.OpenFileSystem(pakPathA, true))
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("*.pak File Not Found!"));
        return 0;
    }

    if (!OpenResourcePaks())
    {
        patchPak.CloseFileSystem();
        return m_bStop ? 4 : 0;
    }
    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Step 2 - PreApplyPakPatch End"));

    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Step 3 - ApplyPakPatch Start"));
    const int nTotalCount = static_cast<int>(m_vecDeleteList.size()) + patchPak.GetFileCount();
    int nCurCount = 0;
    ResetProgress(0, nTotalCount > 0 ? nTotalCount : 1);

    if (!ApplyDeleteList(nCurCount, nTotalCount))
    {
        patchPak.CloseFileSystem();
        CloseResourcePaks();
        return m_bStop ? 4 : 0;
    }

    if (!ApplyPatchList(patchPak, nCurCount, nTotalCount))
    {
        patchPak.CloseFileSystem();
        CloseResourcePaks();
        return m_bStop ? 4 : 0;
    }

    const int copyRes = ApplyCopyList(patchPak, nCurCount, nTotalCount);
    patchPak.CloseFileSystem();
    CloseResourcePaks();

    LogWnd::Log(LogWnd::LogLevel::Info, _T("Patch Step 3 - ApplyPakPatch End"));
    return copyRes;
}
