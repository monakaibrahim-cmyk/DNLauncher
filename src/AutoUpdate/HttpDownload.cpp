#include "stdafx.h"
#include "HttpDownload.h"
#include "../Common/MD5Checksum.h"
#include <mmsystem.h>
#include <string>

CHttpDownload g_HttpDownload;

// ---------------------------------------------------------------------------
// 0x00401000: DelFile — retries deleting a read-only/locked file for up to 5s
// ---------------------------------------------------------------------------
BOOL CHttpDownload::DelFile(LPCTSTR szFilePath)
{
    if (szFilePath == NULL || szFilePath[0] == _T('\0')) {
        return FALSE;
    }

    if (::GetFileAttributes(szFilePath) == INVALID_FILE_ATTRIBUTES) {
        return TRUE;
    }

    DWORD dwStartTime = ::timeGetTime();
    while (!::DeleteFile(szFilePath)) {
        DWORD dwAttrs = ::GetFileAttributes(szFilePath);
        if (dwAttrs == INVALID_FILE_ATTRIBUTES) {
            return TRUE;
        }
        if (dwAttrs & FILE_ATTRIBUTE_READONLY) {
            ::SetFileAttributes(szFilePath, dwAttrs & ~FILE_ATTRIBUTE_READONLY);
        }
        ::Sleep(10);
        if (::timeGetTime() - dwStartTime >= 5000) {
            return FALSE;
        }
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
// 0x00401070: CHttpDownload::CHttpDownload
// ---------------------------------------------------------------------------
CHttpDownload::CHttpDownload()
    : m_hInternetFile(NULL)
    , m_dwTempFileLength(0)
    , m_dwContentLength(0)
    , m_dwTotalFileSize(0)
    , m_dwReadSize(0)
    , m_fDownloadRate(0.0f)
    , m_fPercent(0.0f)
    , m_bStop(FALSE)
    , m_bPaused(FALSE)
{
}

// ---------------------------------------------------------------------------
// 0x00401120: CHttpDownload::~CHttpDownload
// ---------------------------------------------------------------------------
CHttpDownload::~CHttpDownload()
{
    RequestStop();
    Reset();
}

void CHttpDownload::SetActiveHandle(HINTERNET hFile)
{
    ScopeLock<CSyncLock> lock(m_csHandle);
    m_hInternetFile = hFile;
}

void CHttpDownload::CloseActiveHandle()
{
    HINTERNET hToClose = NULL;
    {
        ScopeLock<CSyncLock> lock(m_csHandle);
        hToClose = m_hInternetFile;
        m_hInternetFile = NULL;
    }
    if (hToClose != NULL) {
        ::InternetCloseHandle(hToClose);
    }
}

void CHttpDownload::RequestStop()
{
    ::InterlockedExchange(&m_bStop, TRUE);
    ::InterlockedExchange(&m_bPaused, FALSE);
    CloseActiveHandle();
}

void CHttpDownload::SetPaused(BOOL bPaused)
{
    ::InterlockedExchange(&m_bPaused, bPaused ? TRUE : FALSE);
}

void CHttpDownload::Reset()
{
    CloseActiveHandle();
    m_fDownloadRate    = 0.0f;
    m_fPercent         = 0.0f;
    m_dwTempFileLength = 0;
    m_dwContentLength  = 0;
    m_dwTotalFileSize  = 0;
    m_dwReadSize       = 0;
    ::InterlockedExchange(&m_bStop, FALSE);
    ::InterlockedExchange(&m_bPaused, FALSE);
}

// ---------------------------------------------------------------------------
// 0x00401790: CHttpDownload::GetHttpFileSize
// ---------------------------------------------------------------------------
DWORD CHttpDownload::GetHttpFileSize(HINTERNET hSession, CString strUrl)
{
    if (hSession == NULL || strUrl.IsEmpty() || m_bStop) {
        return 0;
    }

    HINTERNET hFile = ::InternetOpenUrl(
        hSession,
        strUrl,
        _T("Cache-Control: no-cache\r\nPragma: no-cache\r\n"),
        ~0UL,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_DONT_CACHE | INTERNET_FLAG_PRAGMA_NOCACHE,
        0);
    if (hFile == NULL) {
        return 0;
    }

    SetActiveHandle(hFile);

    DWORD dwStatus = 0;
    DWORD dwStatusSize = sizeof(dwStatus);
    if (!::HttpQueryInfo(hFile, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusSize, NULL) ||
        dwStatus < 200 || dwStatus >= 300) {
        SetActiveHandle(NULL);
        ::InternetCloseHandle(hFile);
        return 0;
    }

    TCHAR szContentLen[64] = { 0 };
    DWORD dwLenSize = sizeof(szContentLen);
    DWORD dwIndex = 0;
    DWORD dwFileSize = 0;
    if (::HttpQueryInfo(hFile, HTTP_QUERY_CONTENT_LENGTH, szContentLen, &dwLenSize, &dwIndex)) {
        dwFileSize = static_cast<DWORD>(_ttoi64(szContentLen));
    }

    SetActiveHandle(NULL);
    ::InternetCloseHandle(hFile);
    return dwFileSize;
}

BOOL CHttpDownload::FetchMd5String(const CString& strMd5Url, CString& strOutHex)
{
    strOutHex.Empty();
    if (m_bStop || strMd5Url.IsEmpty()) {
        return FALSE;
    }

    HINTERNET hSession = ::InternetOpen(_T("DNAutoUpdate"), INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (hSession == NULL) {
        return FALSE;
    }

    HINTERNET hUrl = ::InternetOpenUrl(
        hSession,
        strMd5Url,
        _T("Cache-Control: no-cache\r\nPragma: no-cache\r\n"),
        ~0UL,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_DONT_CACHE | INTERNET_FLAG_PRAGMA_NOCACHE,
        0);
    if (hUrl == NULL) {
        ::InternetCloseHandle(hSession);
        return FALSE;
    }

    SetActiveHandle(hUrl);

    DWORD dwStatus = 0;
    DWORD dwStatusLen = sizeof(dwStatus);
    if (!::HttpQueryInfo(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusLen, NULL) ||
        dwStatus < 200 || dwStatus >= 300) {
        SetActiveHandle(NULL);
        ::InternetCloseHandle(hUrl);
        ::InternetCloseHandle(hSession);
        return FALSE;
    }

    char szBuf[256] = { 0 };
    DWORD dwRead = 0;
    std::string raw;
    while (!m_bStop && ::InternetReadFile(hUrl, szBuf, sizeof(szBuf) - 1, &dwRead) && dwRead > 0) {
        raw.append(szBuf, dwRead);
        if (raw.size() >= 256) break;
    }

    SetActiveHandle(NULL);
    ::InternetCloseHandle(hUrl);
    ::InternetCloseHandle(hSession);

    if (m_bStop) {
        return FALSE;
    }

    CString strRemoteMd5(raw.c_str());
    strRemoteMd5.Trim();
    int nSep = strRemoteMd5.FindOneOf(_T(" \t\r\n"));
    if (nSep >= 0) {
        strRemoteMd5 = strRemoteMd5.Left(nSep);
    }
    if (strRemoteMd5.GetLength() != 32) {
        return FALSE;
    }

    strOutHex = strRemoteMd5;
    return TRUE;
}

// ---------------------------------------------------------------------------
// 0x004018D0: CHttpDownload::CheckMD5
// Downloads <m_strUrl>.MD5 (with .md5 lowercase fallback) and compares with CMD5Checksum.
// ---------------------------------------------------------------------------
BOOL CHttpDownload::CheckMD5()
{
    const CString strMd5UrlUpper = m_strUrl + _T(".MD5");
    const CString strMd5UrlLower = m_strUrl + _T(".md5");
    CString strRemoteMd5;

    BOOL bFetched = FALSE;
    for (int nTry = 0; nTry < 3 && !m_bStop; ++nTry) {
        if (FetchMd5String(strMd5UrlUpper, strRemoteMd5) || FetchMd5String(strMd5UrlLower, strRemoteMd5)) {
            bFetched = TRUE;
            break;
        }
    }

    if (!bFetched) {
        return FALSE;
    }

    CString strLocalMd5 = CMD5Checksum::GetMD5(m_strDownloadFilePath);
    return (strLocalMd5.CompareNoCase(strRemoteMd5) == 0) ? TRUE : FALSE;
}

// ---------------------------------------------------------------------------
// 0x004011A0: CHttpDownload::DownloadFile
// ---------------------------------------------------------------------------
int CHttpDownload::DownloadFile(HINTERNET hSession, CString strUrl, CString strSavePath)
{
    if (m_bStop) {
        return DOWNLOAD_STOPPED;
    }

    m_strUrl              = strUrl;
    m_strDownloadFilePath = strSavePath + _T(".tmp");

    DWORD dwHttpFileSize = GetHttpFileSize(hSession, strUrl);
    if (m_bStop) {
        return DOWNLOAD_STOPPED;
    }
    if (dwHttpFileSize == 0) {
        return DOWNLOAD_ERROR;
    }

    // Check if the completed file already exists with matching size (0x00401230)
    CFile fileExist;
    if (fileExist.Open(strSavePath, CFile::modeRead | CFile::shareDenyNone)) {
        ULONGLONG ullExistSize = fileExist.GetLength();
        fileExist.Close();
        if (static_cast<DWORD>(ullExistSize) == dwHttpFileSize) {
            m_dwTotalFileSize = dwHttpFileSize;
            m_dwReadSize      = dwHttpFileSize;
            m_fPercent        = 100.0f;
            return DOWNLOAD_ALREADY_EXISTS;
        }
        DelFile(strSavePath);
    }

    // Open or create the .tmp partial download file (0x004012C0)
    CFile fileTemp;
    if (fileTemp.Open(m_strDownloadFilePath, CFile::modeWrite | CFile::shareExclusive)) {
        m_dwTempFileLength = static_cast<DWORD>(fileTemp.GetLength());
        if (m_dwTempFileLength > dwHttpFileSize) {
            fileTemp.Close();
            DelFile(m_strDownloadFilePath);
            m_dwTempFileLength = 0;
        }
    } else {
        m_dwTempFileLength = 0;
    }

    if (m_dwTempFileLength == 0) {
        if (!fileTemp.Open(m_strDownloadFilePath, CFile::modeCreate | CFile::modeWrite | CFile::shareExclusive)) {
            return DOWNLOAD_ERROR;
        }
    }

    // If the .tmp file has not yet reached the full size, stream remaining bytes via HTTP Range
    if (m_dwTempFileLength < dwHttpFileSize) {
        CString strHeader;
        if (m_dwTempFileLength > 0) {
            strHeader.Format(
                _T("Range:bytes=%lu-\r\nCache-Control:no-cache\r\nPragma:no-cache\r\n"),
                m_dwTempFileLength);
        } else {
            strHeader = _T("Cache-Control:no-cache\r\nPragma:no-cache\r\n");
        }

        HINTERNET hFile = ::InternetOpenUrl(
            hSession,
            m_strUrl,
            strHeader,
            static_cast<DWORD>(strHeader.GetLength()),
            INTERNET_FLAG_RELOAD | INTERNET_FLAG_DONT_CACHE | INTERNET_FLAG_PRAGMA_NOCACHE,
            0);
        if (hFile == NULL) {
            fileTemp.Close();
            return m_bStop ? DOWNLOAD_STOPPED : DOWNLOAD_ERROR;
        }

        SetActiveHandle(hFile);

        DWORD dwStatus = 0;
        DWORD dwStatusSize = sizeof(dwStatus);
        if (!::HttpQueryInfo(hFile, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusSize, NULL) ||
            dwStatus < 200 || dwStatus >= 400) {
            fileTemp.Close();
            SetActiveHandle(NULL);
            ::InternetCloseHandle(hFile);
            if (dwStatus == 416) {
                DelFile(m_strDownloadFilePath);
            }
            return m_bStop ? DOWNLOAD_STOPPED : DOWNLOAD_ERROR;
        }

        // If server ignored Range and returned 200 OK, overwrite .tmp from byte 0
        if (dwStatus == 200 && m_dwTempFileLength > 0) {
            fileTemp.SeekToBegin();
            fileTemp.SetLength(0);
            m_dwTempFileLength = 0;
        }

        TCHAR szContentLen[64] = { 0 };
        DWORD dwLenSize = sizeof(szContentLen);
        DWORD dwIndex = 0;
        if (::HttpQueryInfo(hFile, HTTP_QUERY_CONTENT_LENGTH, szContentLen, &dwLenSize, &dwIndex)) {
            m_dwContentLength = static_cast<DWORD>(_ttoi64(szContentLen));
        } else {
            m_dwContentLength = dwHttpFileSize - m_dwTempFileLength;
        }

        m_dwTotalFileSize = m_dwContentLength + m_dwTempFileLength;
        m_dwReadSize      = m_dwTempFileLength;

        fileTemp.SeekToEnd();

        BYTE  byBuffer[8192];
        DWORD dwStartTick   = ::timeGetTime();
        DWORD dwBytesInTick = 0;

        while (!m_bStop) {
            while (m_bPaused && !m_bStop) {
                ::Sleep(50);
            }
            if (m_bStop) {
                break;
            }

            DWORD dwAvail = 0;
            if (!::InternetQueryDataAvailable(hFile, &dwAvail, 0, 0)) {
                fileTemp.Close();
                SetActiveHandle(NULL);
                ::InternetCloseHandle(hFile);
                return m_bStop ? DOWNLOAD_STOPPED : DOWNLOAD_ERROR;
            }
            if (dwAvail == 0) {
                break;
            }

            DWORD dwToRead = (dwAvail > sizeof(byBuffer)) ? sizeof(byBuffer) : dwAvail;
            DWORD dwBytesRead = 0;
            if (!::InternetReadFile(hFile, byBuffer, dwToRead, &dwBytesRead)) {
                fileTemp.Close();
                SetActiveHandle(NULL);
                ::InternetCloseHandle(hFile);
                return m_bStop ? DOWNLOAD_STOPPED : DOWNLOAD_ERROR;
            }

            if (dwBytesRead == 0) {
                break;
            }

            fileTemp.Write(byBuffer, dwBytesRead);
            m_dwReadSize  += dwBytesRead;
            dwBytesInTick += dwBytesRead;

            DWORD dwNow     = ::timeGetTime();
            DWORD dwElapsed = dwNow - dwStartTick;
            if (dwElapsed > 0) {
                m_fDownloadRate = (static_cast<float>(dwBytesInTick) / 1024.0f) /
                                  (static_cast<float>(dwElapsed) / 1000.0f);
            }
            if (m_dwTotalFileSize > 0) {
                m_fPercent = (static_cast<float>(m_dwReadSize) * 100.0f) /
                             static_cast<float>(m_dwTotalFileSize);
            }
        }

        fileTemp.Close();
        SetActiveHandle(NULL);
        ::InternetCloseHandle(hFile);

        if (m_bStop) {
            return DOWNLOAD_STOPPED;
        }
    } else {
        fileTemp.Close();
        m_dwTotalFileSize = dwHttpFileSize;
        m_dwReadSize      = dwHttpFileSize;
        m_fPercent        = 100.0f;
    }

    // Verify .MD5/.md5 sidecar before committing .tmp -> final path (0x00401690)
    if (!CheckMD5()) {
        DelFile(m_strDownloadFilePath);
        return m_bStop ? DOWNLOAD_STOPPED : DOWNLOAD_ERROR;
    }

    DelFile(strSavePath);
    try {
        CFile::Rename(m_strDownloadFilePath, strSavePath);
    } catch (CFileException* pEx) {
        pEx->Delete();
        return DOWNLOAD_ERROR;
    }

    return DOWNLOAD_SUCCESS;
}
