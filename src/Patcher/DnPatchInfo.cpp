#include "stdafx.h"
#include "Patcher/DnPatchInfo.h"
#define DN_REGION_URLS_ONLY
#include "Launcher/DnRegionConfig.h"

#include <algorithm>
#include <wininet.h>
#include "Common/LogWnd.h"
#include "EtFileSystem/EtFileSystem.h"
#include "tinyxml.h"

#pragma comment(lib, "wininet.lib")

namespace
{
const TCHAR* const kDefaultPatchUrl = DN_DEFAULT_PATCH_URL;
const TCHAR* const kHttpUserAgent   = _T("DNLauncher");
const int kLauncherVersion          = 2; // LAUNCHER_VERSION

bool ExtractTokenAfterPrefix(const CString& token, const TCHAR* prefix, CString& outValue)
{
    const int prefixLen = lstrlen(prefix);
    if (token.GetLength() >= prefixLen && _tcsnicmp(token, prefix, prefixLen) == 0)
    {
        outValue = token.Mid(prefixLen);
        outValue.Trim(_T("\" "));
        return true;
    }
    return false;
}

CString StripExecutableFromCmdLine(const CString& strFullCmdLine)
{
    CString cmd = strFullCmdLine;
    cmd.TrimLeft();
    if (cmd.IsEmpty())
    {
        return CString();
    }

    int pos = 0;
    if (cmd[0] == _T('"'))
    {
        int endQuote = cmd.Find(_T('"'), 1);
        pos = (endQuote >= 0) ? (endQuote + 1) : cmd.GetLength();
    }
    else
    {
        while (pos < cmd.GetLength() && !_istspace(cmd[pos]))
        {
            ++pos;
        }
    }

    CString rest = cmd.Mid(pos);
    rest.Trim();
    return rest;
}

void ApplyEndpointTags(const TiXmlElement* pElem, SPartitionInfo& part)
{
    for (const TiXmlElement* child = pElem->FirstChildElement(); child != NULL; child = child->NextSiblingElement())
    {
        const char* tag = child->Value();
        if (tag == NULL) continue;

        if (_stricmp(tag, "guidepage") == 0)
        {
            const char* addr = child->Attribute("addr");
            if (addr != NULL) part.strGuidepageUrl = CString(CA2W(addr, CP_UTF8));
        }
        else if (_stricmp(tag, "homepage") == 0)
        {
            const char* addr = child->Attribute("addr");
            if (addr != NULL) part.strHomepageUrl = CString(CA2W(addr, CP_UTF8));
        }
        else if (_stricmp(tag, "version") == 0)
        {
            const char* addr = child->Attribute("addr");
            if (addr != NULL) part.strVersionUrl = CString(CA2W(addr, CP_UTF8));
        }
        else if (_stricmp(tag, "update") == 0)
        {
            const char* addr = child->Attribute("addr");
            if (addr != NULL) part.strPatchUrl = CString(CA2W(addr, CP_UTF8));
        }
        else if (_stricmp(tag, "statetest") == 0)
        {
            const char* text = child->Attribute("addr");
            if (text == NULL) text = child->GetText();
            if (text != NULL) part.strStateTest = CString(CA2W(text, CP_UTF8));
        }
        else if (_stricmp(tag, "login") == 0)
        {
            SLoginServerInfo login;
            const char* addr = child->Attribute("addr");
            if (addr != NULL) login.strAddr = CString(CA2W(addr, CP_UTF8));
            int port = 0;
            child->QueryIntAttribute("port", &port);
            login.wPort = static_cast<WORD>(port);
            if (!login.strAddr.IsEmpty() && login.wPort != 0)
            {
                part.vecLoginServer.push_back(login);
            }
        }
    }
}
} // namespace

CDnPatchInfo& CDnPatchInfo::GetInstance()
{
    static CDnPatchInfo instance;
    return instance;
}

CDnPatchInfo::CDnPatchInfo()
    : m_strPatchUrl(kDefaultPatchUrl)
    , m_strCustomConfig(_T("PatchConfigList.xml"))
    , m_wLoginPort(14300)
    , m_nClientVersion(-1)
    , m_nServerVersion(-1)
    , m_nNextVersion(0)
    , m_nModuleVersion(0)
    , m_nErrorCode(0)
    , m_nSelectChannelIndex(0)
    , m_nSelectPartitionIndex(0)
    , m_bInit(FALSE)
    , m_bFirstPatch(FALSE)
    , m_bUseCommandLinePatch(FALSE)
    , m_bEnablePatchVersionCheck(TRUE)
    , m_hInstanceMutex(NULL)
{
    TCHAR szDir[MAX_PATH] = {};
    ::GetCurrentDirectory(MAX_PATH, szDir);
    m_strClientPath = szDir;
}

CDnPatchInfo::~CDnPatchInfo()
{
}

void CDnPatchInfo::SetInstanceMutex(HANDLE hMutex)
{
    ::InterlockedExchangePointer(reinterpret_cast<PVOID*>(&m_hInstanceMutex), hMutex);
}

void CDnPatchInfo::ReleaseInstanceMutex()
{
    HANDLE hMutex = static_cast<HANDLE>(
        ::InterlockedExchangePointer(reinterpret_cast<PVOID*>(&m_hInstanceMutex), NULL));
    if (hMutex != NULL)
    {
        ::CloseHandle(hMutex);
    }
}

CString CDnPatchInfo::EnsureTrailingSlash(const CString& strUrl)
{
    if (strUrl.IsEmpty())
    {
        return strUrl;
    }
    TCHAR lastChar = strUrl[strUrl.GetLength() - 1];
    if (lastChar != _T('/') && lastChar != _T('\\'))
    {
        return strUrl + _T('/');
    }
    return strUrl;
}

CString CDnPatchInfo::EnsureTrailingBackslash(const CString& strPath)
{
    if (strPath.IsEmpty())
    {
        return strPath;
    }
    TCHAR lastChar = strPath[strPath.GetLength() - 1];
    if (lastChar != _T('\\') && lastChar != _T('/'))
    {
        return strPath + _T('\\');
    }
    return strPath;
}

CString CDnPatchInfo::Utf8ToWide(const char* szText)
{
    if (szText == NULL)
    {
        return CString();
    }
    return CString(CA2W(szText, CP_UTF8));
}

bool CDnPatchInfo::Init(const TCHAR* szCmdLine)
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("PatchInfo Init Start!"));

    m_bInit = FALSE;
    m_bFirstPatch = FALSE;
    m_bUseCommandLinePatch = FALSE;
    m_vecChannelList.clear();
    m_vecSkipVersion.clear();
    m_strPatchUrl = kDefaultPatchUrl;
    m_strVersionUrl.Empty();
    m_strHomepageUrl.Empty();
    m_strGuidepageUrl.Empty();
    m_strStateText.Empty();
    m_strLoginIp.Empty();
    m_strLoginPortList.Empty();
    m_wLoginPort = 14300;
    m_strCustomChannel.Empty();
    m_strCustomConfig = _T("PatchConfigList.xml");
    m_strPassThroughArgs.Empty();
    m_nClientVersion = -1;
    m_nServerVersion = -1;
    m_nNextVersion = 0;
    m_nModuleVersion = 0;
    m_nErrorCode = 0;
    m_nSelectChannelIndex = 0;
    m_nSelectPartitionIndex = 0;

    TCHAR szCurDir[MAX_PATH] = {};
    ::GetCurrentDirectory(MAX_PATH, szCurDir);
    m_strClientPath = szCurDir;

    const CString localIni = m_strClientPath + _T("\\LocalURL.ini");
    ParseLocalUrlIni(localIni);

    CString cmd = (szCmdLine != NULL)
        ? CString(szCmdLine)
        : StripExecutableFromCmdLine(CString(::GetCommandLine()));
    cmd.Trim();
    m_strOriginalCmdLine = cmd;
    ParseCommandLine(cmd);

    if (!m_bUseCommandLinePatch)
    {
        bool bLoadedLocalCfg = ReadLocalPatchConfig();
        if (!bLoadedLocalCfg && !LoadPatchConfigList())
        {
            if (m_nErrorCode == INIT_ERROR_NONE)
            {
                m_nErrorCode = INIT_ERROR_PATCHCONFIGLIST_DOWNLOAD;
            }
            LogWnd::Log(LogWnd::LogLevel::Error, _T("PatchConfigList load failed (E:%d)."), m_nErrorCode);
            return false;
        }
        if (m_vecChannelList.empty())
        {
            m_nErrorCode = INIT_ERROR_SET_PATCHINFO;
            LogWnd::Log(LogWnd::LogLevel::Error, _T("PatchConfigList has no channels (E:%d)."), m_nErrorCode);
            return false;
        }
        if (!m_strCustomChannel.IsEmpty())
        {
            for (size_t i = 0; i < m_vecChannelList.size(); ++i)
            {
                if (m_vecChannelList[i].strChannelName.CompareNoCase(m_strCustomChannel) == 0)
                {
                    m_nSelectChannelIndex = static_cast<int>(i);
                    break;
                }
            }
        }
        if (!SelectChannelAndPartition(m_nSelectChannelIndex, m_nSelectPartitionIndex))
        {
            if (m_nErrorCode == INIT_ERROR_NONE)
            {
                m_nErrorCode = INIT_ERROR_SET_PATCHINFO;
            }
            return false;
        }
    }

    if (m_strLoginIp.IsEmpty() || (m_strLoginPortList.IsEmpty() && m_wLoginPort == 0))
    {
        m_nErrorCode = INIT_ERROR_SET_PARAMETER;
        LogWnd::Log(LogWnd::LogLevel::Error, _T("SetParameter failed: Login IP/Port is empty (E:%d)."), m_nErrorCode);
        return false;
    }

    if (m_strVersionUrl.IsEmpty() && !m_strPatchUrl.IsEmpty())
    {
        m_strVersionUrl = EnsureTrailingSlash(m_strPatchUrl);
    }

    LoadPatchVersionInfo();
    m_bInit = TRUE;
    LogWnd::Log(LogWnd::LogLevel::Info, _T("PatchInfo Init Success!"));
    return true;
}

void CDnPatchInfo::ParseCommandLine(const CString& strCmdLine)
{
    bool bSetPatchUrlInThisCall = false;
    bool bSetVersionUrlInThisCall = false;

    int curPos = 0;
    while (curPos < strCmdLine.GetLength())
    {
        while (curPos < strCmdLine.GetLength() && _istspace(strCmdLine[curPos]))
        {
            ++curPos;
        }
        if (curPos >= strCmdLine.GetLength()) break;

        CString token;
        bool bWasQuoted = false;
        if (strCmdLine[curPos] == _T('"'))
        {
            bWasQuoted = true;
            ++curPos;
            int endQuote = strCmdLine.Find(_T('"'), curPos);
            if (endQuote < 0)
            {
                token = strCmdLine.Mid(curPos);
                curPos = strCmdLine.GetLength();
            }
            else
            {
                token = strCmdLine.Mid(curPos, endQuote - curPos);
                curPos = endQuote + 1;
            }
        }
        else
        {
            int nextSpace = curPos;
            while (nextSpace < strCmdLine.GetLength() && !_istspace(strCmdLine[nextSpace]))
            {
                ++nextSpace;
            }
            token = strCmdLine.Mid(curPos, nextSpace - curPos);
            curPos = nextSpace;
        }

        CString value;
        if (ExtractTokenAfterPrefix(token, _T("urlpatch:"), value))
        {
            m_strPatchUrl = EnsureTrailingSlash(value);
            m_bUseCommandLinePatch = TRUE;
            bSetPatchUrlInThisCall = true;
        }
        else if (ExtractTokenAfterPrefix(token, _T("urlversion:"), value))
        {
            m_strVersionUrl = EnsureTrailingSlash(value);
            bSetVersionUrlInThisCall = true;
        }
        else if (ExtractTokenAfterPrefix(token, _T("guidepage:"), value))
        {
            m_strGuidepageUrl = value;
        }
        else if (ExtractTokenAfterPrefix(token, _T("homepage:"), value))
        {
            m_strHomepageUrl = value;
        }
        else if (ExtractTokenAfterPrefix(token, _T("ip:"), value))
        {
            m_strLoginIp = value;
        }
        else if (ExtractTokenAfterPrefix(token, _T("port:"), value))
        {
            m_wLoginPort = static_cast<WORD>(_ttoi(value));
            m_strLoginPortList = value;
        }
        else if (ExtractTokenAfterPrefix(token, _T("CustomChannel:"), value) ||
                 ExtractTokenAfterPrefix(token, _T("CustomChannel="), value))
        {
            m_strCustomChannel = value;
        }
        else if (ExtractTokenAfterPrefix(token, _T("CustomConfig:"), value) ||
                 ExtractTokenAfterPrefix(token, _T("CustomConfig="), value))
        {
            m_strCustomConfig = value;
        }
        else if (_tcsnicmp(token, _T("http://"), 7) == 0 || _tcsnicmp(token, _T("https://"), 8) == 0)
        {
            if (token.Right(4).CompareNoCase(_T(".xml")) == 0)
            {
                int lastSlash = token.ReverseFind(_T('/'));
                if (lastSlash > 7)
                {
                    m_strPatchUrl = EnsureTrailingSlash(token.Left(lastSlash + 1));
                    m_strCustomConfig = token.Mid(lastSlash + 1);
                }
                else
                {
                    m_strPatchUrl = EnsureTrailingSlash(token);
                }
            }
            else
            {
                m_strPatchUrl = EnsureTrailingSlash(token);
            }
            bSetPatchUrlInThisCall = true;
        }
        else if (!token.IsEmpty())
        {
            // Preserve unrecognized arguments (e.g. portal auth tokens or /custom flags) for DragonNest.exe
            if (!m_strPassThroughArgs.IsEmpty())
            {
                m_strPassThroughArgs += _T(' ');
            }
            if (bWasQuoted)
            {
                m_strPassThroughArgs += _T('"') + token + _T('"');
            }
            else
            {
                m_strPassThroughArgs += token;
            }
        }
    }

    if (bSetPatchUrlInThisCall && !bSetVersionUrlInThisCall)
    {
        m_strVersionUrl = EnsureTrailingSlash(m_strPatchUrl);
    }
    else if (m_strVersionUrl.IsEmpty() && !m_strPatchUrl.IsEmpty())
    {
        m_strVersionUrl = EnsureTrailingSlash(m_strPatchUrl);
    }
}

bool CDnPatchInfo::ParseLocalUrlIni(const CString& strIniPath)
{
    if (::GetFileAttributes(strIniPath) == INVALID_FILE_ATTRIBUTES)
    {
        return false;
    }

    TCHAR szBuf[1024] = {};
    if (::GetPrivateProfileString(_T("URL"), _T("PatchURL"), _T(""), szBuf, _countof(szBuf), strIniPath) > 0)
    {
        CString iniUrl(szBuf);
        iniUrl.Trim();
        if (iniUrl.Right(4).CompareNoCase(_T(".xml")) == 0)
        {
            int lastSlash = iniUrl.ReverseFind(_T('/'));
            if (lastSlash > 7)
            {
                m_strPatchUrl = EnsureTrailingSlash(iniUrl.Left(lastSlash + 1));
                m_strCustomConfig = iniUrl.Mid(lastSlash + 1);
            }
            else
            {
                m_strPatchUrl = EnsureTrailingSlash(iniUrl);
            }
        }
        else
        {
            m_strPatchUrl = EnsureTrailingSlash(iniUrl);
        }
    }
    if (::GetPrivateProfileString(_T("URL"), _T("VersionURL"), _T(""), szBuf, _countof(szBuf), strIniPath) > 0)
    {
        m_strVersionUrl = EnsureTrailingSlash(szBuf);
    }
    if (::GetPrivateProfileString(_T("URL"), _T("GuidePage"), _T(""), szBuf, _countof(szBuf), strIniPath) > 0)
    {
        m_strGuidepageUrl = szBuf;
    }
    if (::GetPrivateProfileString(_T("URL"), _T("HomePage"), _T(""), szBuf, _countof(szBuf), strIniPath) > 0)
    {
        m_strHomepageUrl = szBuf;
    }

    // Also support original DNLauncher.exe (0x0040a8d9..0x0040a953) raw token / fscanf("%s") format
    // (bare URL or urlpatch:/urlversion:/guidepage:/homepage:/ip:/port: tokens)
    HANDLE hFile = ::CreateFile(strIniPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile != INVALID_HANDLE_VALUE)
    {
        DWORD dwSize = ::GetFileSize(hFile, NULL);
        if (dwSize > 0 && dwSize != INVALID_FILE_SIZE && dwSize < 65536)
        {
            std::vector<char> raw(dwSize + 1, 0);
            DWORD dwRead = 0;
            if (::ReadFile(hFile, raw.data(), dwSize, &dwRead, NULL) && dwRead > 0)
            {
                CString strContent = Utf8ToWide(raw.data());
                int linePos = 0;
                while (linePos < strContent.GetLength())
                {
                    int nextLine = strContent.Find(_T('\n'), linePos);
                    CString line = (nextLine < 0)
                        ? strContent.Mid(linePos)
                        : strContent.Mid(linePos, nextLine - linePos);
                    linePos = (nextLine < 0) ? strContent.GetLength() : (nextLine + 1);

                    line.Trim();
                    if (line.IsEmpty() || line[0] == _T('[') || line[0] == _T(';') || line[0] == _T('#'))
                    {
                        continue;
                    }

                    // Skip standard INI key=value lines already handled by GetPrivateProfileString
                    int eqPos = line.Find(_T('='));
                    int colonPos = line.Find(_T(':'));
                    if (eqPos > 0 && (colonPos < 0 || eqPos < colonPos))
                    {
                        continue;
                    }

                    if (_tcsnicmp(line, _T("http://"), 7) == 0 || _tcsnicmp(line, _T("https://"), 8) == 0)
                    {
                        CString bareUrl = line;
                        int spacePos = bareUrl.FindOneOf(_T(" \t\r\n"));
                        if (spacePos > 0)
                        {
                            bareUrl = bareUrl.Left(spacePos);
                        }
                        if (bareUrl.Right(4).CompareNoCase(_T(".xml")) == 0)
                        {
                            int lastSlash = bareUrl.ReverseFind(_T('/'));
                            if (lastSlash > 7)
                            {
                                m_strPatchUrl = EnsureTrailingSlash(bareUrl.Left(lastSlash + 1));
                                m_strCustomConfig = bareUrl.Mid(lastSlash + 1);
                            }
                            else
                            {
                                m_strPatchUrl = EnsureTrailingSlash(bareUrl);
                            }
                        }
                        else
                        {
                            m_strPatchUrl = EnsureTrailingSlash(bareUrl);
                        }
                    }
                    else
                    {
                        CString savedPassThrough = m_strPassThroughArgs;
                        ParseCommandLine(line);
                        m_strPassThroughArgs = savedPassThrough;
                    }
                }
            }
        }
        ::CloseHandle(hFile);
    }

    if (m_strVersionUrl.IsEmpty() && !m_strPatchUrl.IsEmpty())
    {
        m_strVersionUrl = EnsureTrailingSlash(m_strPatchUrl);
    }
    return true;
}

bool CDnPatchInfo::ReadLocalPatchConfig()
{
    // Read optional local PatchConfig.cfg in module or client directory
    CString cfgPath = m_strClientPath + _T("\\PatchConfig.cfg");
    if (::GetFileAttributes(cfgPath) == INVALID_FILE_ATTRIBUTES)
    {
        TCHAR szModPath[MAX_PATH] = {};
        if (::GetModuleFileName(NULL, szModPath, MAX_PATH) > 0)
        {
            CString modDir(szModPath);
            int slash = modDir.ReverseFind(_T('\\'));
            if (slash > 0)
            {
                cfgPath = modDir.Left(slash) + _T("\\PatchConfig.cfg");
            }
        }
    }

    if (::GetFileAttributes(cfgPath) == INVALID_FILE_ATTRIBUTES)
    {
        return false;
    }

    HANDLE hFile = ::CreateFile(cfgPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    DWORD dwSize = ::GetFileSize(hFile, NULL);
    if (dwSize == 0 || dwSize == INVALID_FILE_SIZE || dwSize >= 65536)
    {
        ::CloseHandle(hFile);
        return false;
    }

    std::vector<char> raw(dwSize + 1, 0);
    DWORD dwRead = 0;
    BOOL ok = ::ReadFile(hFile, raw.data(), dwSize, &dwRead, NULL);
    ::CloseHandle(hFile);
    if (!ok || dwRead == 0)
    {
        return false;
    }

    CString content = Utf8ToWide(raw.data());
    SPartitionInfo part;
    part.nPartitionId = 100;
    part.bOpen = TRUE;
    part.strPartitionName = _T("CustomConfig");

    CString loginIp;
    WORD loginPort = 0;

    int linePos = 0;
    while (linePos < content.GetLength())
    {
        int nextLine = content.Find(_T('\n'), linePos);
        CString line = (nextLine < 0)
            ? content.Mid(linePos)
            : content.Mid(linePos, nextLine - linePos);
        linePos = (nextLine < 0) ? content.GetLength() : (nextLine + 1);

        line.Trim();
        if (line.IsEmpty() || line[0] == _T(';') || line[0] == _T('#'))
        {
            continue;
        }

        CString value;
        if (ExtractTokenAfterPrefix(line, _T("urlpatch:"), value))
            part.strPatchUrl = EnsureTrailingSlash(value);
        else if (ExtractTokenAfterPrefix(line, _T("urlversion:"), value))
            part.strVersionUrl = EnsureTrailingSlash(value);
        else if (ExtractTokenAfterPrefix(line, _T("guidepage:"), value))
            part.strGuidepageUrl = value;
        else if (ExtractTokenAfterPrefix(line, _T("homepage:"), value))
            part.strHomepageUrl = value;
        else if (ExtractTokenAfterPrefix(line, _T("ip:"), value))
            loginIp = value;
        else if (ExtractTokenAfterPrefix(line, _T("port:"), value))
            loginPort = static_cast<WORD>(_ttoi(value));
    }

    if (part.strPatchUrl.IsEmpty() && loginIp.IsEmpty())
    {
        return false;
    }

    if (!loginIp.IsEmpty() && loginPort != 0)
    {
        SLoginServerInfo login;
        login.strAddr = loginIp;
        login.wPort = loginPort;
        part.vecLoginServer.push_back(login);
    }

    SChannelListData ch;
    ch.strChannelName = _T("CustomChannel");
    ch.vecPartition.push_back(part);

    m_vecChannelList.clear();
    m_vecChannelList.push_back(ch);
    return true;
}

CString CDnPatchInfo::GetString(UINT nBaseId) const
{
    CString strResult;
    strResult.LoadString(nBaseId);
    return strResult;
}

bool CDnPatchInfo::ParsePatchConfigXml(const char* szXmlFilePath)
{
    if (szXmlFilePath == NULL)
    {
        return false;
    }

    TiXmlDocument doc;
    if (!doc.LoadFile(szXmlFilePath))
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("%S Files - Parsing Failed."), szXmlFilePath);
        m_nErrorCode = 6;
        return false;
    }

    m_vecChannelList.clear();

    const TiXmlElement* pRoot = doc.RootElement();
    if (pRoot == NULL)
    {
        m_nErrorCode = 6;
        return false;
    }

    auto parseChannelElement = [&](const TiXmlElement* pChElem)
    {
        SChannelListData ch;
        const char* chName = pChElem->Attribute("channel_name");
        if (chName != NULL) ch.strChannelName = Utf8ToWide(chName);

        SPartitionInfo channelDefaults;
        ApplyEndpointTags(pChElem, channelDefaults);
        ch.strGuidepageUrl = channelDefaults.strGuidepageUrl;
        ch.strHomepageUrl = channelDefaults.strHomepageUrl;
        ch.strVersionUrl = channelDefaults.strVersionUrl;
        ch.strPatchUrl = channelDefaults.strPatchUrl;
        ch.strStateTest = channelDefaults.strStateTest;

        for (const TiXmlElement* pLocal = pChElem->FirstChildElement("Local");
             pLocal != NULL;
             pLocal = pLocal->NextSiblingElement("Local"))
        {
            SPartitionInfo part = channelDefaults;
            part.vecLoginServer.clear();

            const char* localName = pLocal->Attribute("local_name");
            if (localName != NULL) part.strPartitionName = Utf8ToWide(localName);

            int val = 0;
            if (pLocal->QueryIntAttribute("partitionid", &val) == TIXML_SUCCESS)
                part.nPartitionId = val;
            if (pLocal->QueryIntAttribute("open", &val) == TIXML_SUCCESS)
                part.bOpen = (val != 0);
            if (pLocal->QueryIntAttribute("new", &val) == TIXML_SUCCESS)
                part.bNew = (val != 0);

            ApplyEndpointTags(pLocal, part);
            ch.vecPartition.push_back(part);
        }

        if (ch.vecPartition.empty() && (!channelDefaults.vecLoginServer.empty() || !ch.strPatchUrl.IsEmpty()))
        {
            channelDefaults.strPartitionName = ch.strChannelName;
            ch.vecPartition.push_back(channelDefaults);
        }

        m_vecChannelList.push_back(ch);
    };

    if (_stricmp(pRoot->Value(), "ChannelList") == 0)
    {
        parseChannelElement(pRoot);
    }
    else
    {
        for (const TiXmlElement* pCh = pRoot->FirstChildElement("ChannelList");
             pCh != NULL;
             pCh = pCh->NextSiblingElement("ChannelList"))
        {
            parseChannelElement(pCh);
        }
    }

    return !m_vecChannelList.empty();
}

bool CDnPatchInfo::SelectChannelAndPartition(int nChannelIndex, int nPartitionIndex)
{
    if (nChannelIndex < 0 || nChannelIndex >= static_cast<int>(m_vecChannelList.size()))
    {
        return false;
    }
    const SChannelListData& ch = m_vecChannelList[nChannelIndex];
    if (nPartitionIndex < 0 || nPartitionIndex >= static_cast<int>(ch.vecPartition.size()))
    {
        return false;
    }

    m_nSelectChannelIndex = nChannelIndex;
    m_nSelectPartitionIndex = nPartitionIndex;

    const SPartitionInfo& part = ch.vecPartition[nPartitionIndex];
    if (!part.strHomepageUrl.IsEmpty()) m_strHomepageUrl = part.strHomepageUrl;
    if (!part.strGuidepageUrl.IsEmpty()) m_strGuidepageUrl = part.strGuidepageUrl;
    if (!part.strVersionUrl.IsEmpty()) m_strVersionUrl = EnsureTrailingSlash(part.strVersionUrl);
    if (!part.strPatchUrl.IsEmpty()) m_strPatchUrl = EnsureTrailingSlash(part.strPatchUrl);
    if (!part.strStateTest.IsEmpty()) m_strStateText = part.strStateTest;

    if (part.vecLoginServer.empty())
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("LoginServerList is Empty!"));
        m_nErrorCode = 9;
        return false;
    }

    m_strLoginIp.Empty();
    m_strLoginPortList.Empty();
    m_wLoginPort = part.vecLoginServer[0].wPort;

    for (size_t i = 0; i < part.vecLoginServer.size(); ++i)
    {
        CString portStr;
        portStr.Format(_T("%u"), static_cast<unsigned>(part.vecLoginServer[i].wPort));
        if (i > 0)
        {
            m_strLoginIp += _T(";");
            m_strLoginPortList += _T(";");
        }
        m_strLoginIp += part.vecLoginServer[i].strAddr;
        m_strLoginPortList += portStr;
    }

    return true;
}

bool CDnPatchInfo::DownloadSmallFile(const CString& strUrl, const CString& strLocalPath)
{
    if (strUrl.IsEmpty() || strLocalPath.IsEmpty())
    {
        return false;
    }

    HINTERNET hSession = ::InternetOpen(kHttpUserAgent, INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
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
        DWORD dwErr = ::GetLastError();
        LogWnd::Log(LogWnd::LogLevel::Warning, _T("HTTP GET failed [%s] (WinINet err=%lu)"),
            static_cast<const TCHAR*>(strUrl), dwErr);
        ::InternetCloseHandle(hSession);
        return false;
    }

    DWORD dwStatus = 0;
    DWORD dwStatusLen = sizeof(dwStatus);
    if (!::HttpQueryInfo(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &dwStatus, &dwStatusLen, NULL) ||
        dwStatus < 200 || dwStatus >= 300)
    {
        LogWnd::Log(LogWnd::LogLevel::Warning, _T("HTTP GET rejected [%s] (status=%lu)"),
            static_cast<const TCHAR*>(strUrl), dwStatus);
        ::InternetCloseHandle(hUrl);
        ::InternetCloseHandle(hSession);
        return false;
    }

    const CString tmpPath = strLocalPath + _T(".part");
    HANDLE hFile = ::CreateFile(tmpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        ::InternetCloseHandle(hUrl);
        ::InternetCloseHandle(hSession);
        return false;
    }

    char buf[8192];
    DWORD dwRead = 0;
    bool bError = false;
    while (true)
    {
        if (!::InternetReadFile(hUrl, buf, sizeof(buf), &dwRead))
        {
            bError = true;
            break;
        }
        if (dwRead == 0)
        {
            break;
        }
        DWORD dwWritten = 0;
        if (!::WriteFile(hFile, buf, dwRead, &dwWritten, NULL) || dwWritten != dwRead)
        {
            bError = true;
            break;
        }
    }

    ::CloseHandle(hFile);
    ::InternetCloseHandle(hUrl);
    ::InternetCloseHandle(hSession);

    if (bError)
    {
        ::DeleteFile(tmpPath);
        return false;
    }

    if (!::MoveFileEx(tmpPath, strLocalPath, MOVEFILE_REPLACE_EXISTING))
    {
        ::DeleteFile(tmpPath);
        return false;
    }

    return true;
}

bool CDnPatchInfo::LoadPatchConfigList()
{
    const CString fileName = m_strCustomConfig.IsEmpty() ? CString(_T("PatchConfigList.xml")) : m_strCustomConfig;
    const CString localXml = m_strClientPath + _T("\\") + fileName;
    const CString downloadedXml = localXml + _T(".dl");

    LogWnd::Log(LogWnd::LogLevel::Info, _T("DownLoad PatchConfigList (FileName %s)"), static_cast<const TCHAR*>(fileName));

    const CString url = EnsureTrailingSlash(m_strPatchUrl) + fileName;
    bool bDownloaded = false;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        if (DownloadSmallFile(url, downloadedXml))
        {
            bDownloaded = true;
            break;
        }
    }

    CString xmlToParse;
    if (bDownloaded)
    {
        xmlToParse = downloadedXml;
    }
    else if (::GetFileAttributes(localXml) != INVALID_FILE_ATTRIBUTES)
    {
        // Use pre-existing local offline PatchConfigList.xml without deleting it
        xmlToParse = localXml;
    }
    else
    {
        m_nErrorCode = INIT_ERROR_PATCHCONFIGLIST_DOWNLOAD;
        return false;
    }

    LogWnd::Log(LogWnd::LogLevel::Info, _T("Parsing PatchConfigList"));
    CStringA xmlPathA(xmlToParse);
    bool ok = ParsePatchConfigXml(xmlPathA);
    if (bDownloaded)
    {
        ::DeleteFile(downloadedXml);
    }
    return ok;
}

int CDnPatchInfo::ParseVersionBuffer(
    const char* pData,
    DWORD dwSize,
    int& nOutVersion,
    int& nOutModule,
    int* pOutNextVersion,
    std::vector<int>* pOutSkipVersions)
{
    if (pData == NULL || dwSize == 0)
    {
        return -1;
    }

    std::string content(pData, dwSize);
    size_t pos = 0;
    int parsedVersion = -1;
    while (pos < content.size())
    {
        size_t eol = content.find_first_of("\r\n", pos);
        if (eol == std::string::npos)
        {
            eol = content.size();
        }
        std::string line = content.substr(pos, eol - pos);
        pos = eol + 1;

        char szKey[128] = {};
        char szVal[128] = {};
        if (sscanf_s(line.c_str(), "%127s %127s",
                szKey, static_cast<unsigned>(sizeof(szKey)),
                szVal, static_cast<unsigned>(sizeof(szVal))) == 2)
        {
            if (_stricmp(szKey, "version") == 0)
            {
                parsedVersion = atoi(szVal);
                nOutVersion = parsedVersion;
            }
            else if (_stricmp(szKey, "module") == 0)
            {
                nOutModule = atoi(szVal);
            }
            else if (_stricmp(szKey, "nextversion") == 0)
            {
                if (pOutNextVersion != NULL)
                {
                    *pOutNextVersion = atoi(szVal);
                }
            }
            else if (_stricmp(szKey, "skipnum") == 0)
            {
                if (pOutSkipVersions != NULL)
                {
                    int nSkip = atoi(szVal);
                    if (std::find(pOutSkipVersions->begin(), pOutSkipVersions->end(), nSkip) == pOutSkipVersions->end())
                    {
                        pOutSkipVersions->push_back(nSkip);
                    }
                }
            }
        }
    }
    return parsedVersion;
}

bool CDnPatchInfo::LoadPatchVersionInfo()
{
    LogWnd::Log(LogWnd::LogLevel::Info, _T("LoadPatchVersionInfo"));
    LoadClientVersion();
    LoadServerVersion();
    LogWnd::Log(LogWnd::LogLevel::Info, _T("LoadPatchVersionInfo Complete : Client Ver[%d] / Server Ver[%d]"),
        m_nClientVersion, m_nServerVersion);
    return (m_nClientVersion != -1 && m_nServerVersion != -1);
}

bool CDnPatchInfo::LoadClientVersion()
{
    m_nClientVersion = -1;
    int parsedModule = -1;

    // 1. Read Resource00.pak\version.cfg first
    const CString resPakPath = m_strClientPath + _T("\\Resource00.pak");
    const bool bHasResPak = (::GetFileAttributes(resPakPath) != INVALID_FILE_ATTRIBUTES);
    bool bFoundInPak = false;

    if (bHasResPak)
    {
        CStringA resPakPathA(resPakPath);
        CEtPackingFile pak;
        if (pak.OpenFileSystem(resPakPathA, true))
        {
            CEtFileHandle* pVerFile = pak.OpenFile("\\version.cfg");
            if (pVerFile == NULL)
            {
                pVerFile = pak.OpenFile("version.cfg");
            }
            if (pVerFile != NULL)
            {
                ParseVersionBuffer(pVerFile->GetData(), pVerFile->GetOriginalSize(), m_nClientVersion, parsedModule);
                delete pVerFile;
                if (m_nClientVersion >= 0)
                {
                    bFoundInPak = true;
                }
            }
            pak.CloseFileSystem();
        }
        else
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Fail to Read Resource Pak"));
        }
    }

    // 2. Fallback to loose Version.cfg if not found inside Resource00.pak
    if (!bFoundInPak)
    {
        const CString versionCfgPath = m_strClientPath + _T("\\Version.cfg");
        HANDLE hFile = ::CreateFile(versionCfgPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hFile != INVALID_HANDLE_VALUE)
        {
            DWORD dwSize = ::GetFileSize(hFile, NULL);
            if (dwSize > 0 && dwSize != INVALID_FILE_SIZE && dwSize < 65536)
            {
                std::vector<char> buf(dwSize + 1, 0);
                DWORD dwRead = 0;
                if (::ReadFile(hFile, buf.data(), dwSize, &dwRead, NULL))
                {
                    ParseVersionBuffer(buf.data(), dwRead, m_nClientVersion, parsedModule);
                }
            }
            ::CloseHandle(hFile);
        }

        // Sync missing \version.cfg back into Resource00.pak
        if (m_nClientVersion >= 0 && bHasResPak)
        {
            const int syncModule = (parsedModule >= 0) ? parsedModule : m_nClientVersion;
            char szVer[256] = {};
            sprintf_s(szVer, "Version %d\r\nModule %d", m_nClientVersion, syncModule);
            CStringA resPakPathA(resPakPath);
            CEtPackingFile pak;
            if (pak.OpenFileSystem(resPakPathA, false))
            {
                pak.AddFile("\\version.cfg", szVer, static_cast<int>(strlen(szVer)));
                pak.CloseFileSystem();
            }
        }
    }

    if (m_nClientVersion < 0)
    {
        DnFirstPatchInfo::GetInstance().SetLocalModuleVersion(-1);
        DnFirstPatchInfo::GetInstance().SetFirstPatchStatus(1);
        LogWnd::Log(LogWnd::LogLevel::Error, _T("Fail to load client version"));
        return false;
    }

    m_nModuleVersion = (parsedModule >= 0) ? parsedModule : m_nClientVersion;
    DnFirstPatchInfo::GetInstance().SetLocalModuleVersion(m_nModuleVersion);
    return true;
}

bool CDnPatchInfo::LoadServerVersion()
{
    m_nServerVersion = -1;
    m_nNextVersion = 0;
    m_vecSkipVersion.clear();

    CString baseUrl = m_strVersionUrl.IsEmpty() ? m_strPatchUrl : m_strVersionUrl;
    const CString url = EnsureTrailingSlash(baseUrl) + _T("PatchInfoServer.cfg");
    const CString localCfg = m_strClientPath + _T("\\PatchInfoServer.cfg");
    const CString downloadedCfg = localCfg + _T(".dl");

    bool bDownloaded = false;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        if (DownloadSmallFile(url, downloadedCfg))
        {
            bDownloaded = true;
            break;
        }
    }

    CString cfgToRead;
    if (bDownloaded)
    {
        cfgToRead = downloadedCfg;
    }
    else if (::GetFileAttributes(localCfg) != INVALID_FILE_ATTRIBUTES)
    {
        cfgToRead = localCfg;
    }
    else
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("PatchInfoServer.cfg download Failed!"));
        return false;
    }

    HANDLE hFile = ::CreateFile(cfgToRead, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile != INVALID_HANDLE_VALUE)
    {
        DWORD dwSize = ::GetFileSize(hFile, NULL);
        if (dwSize > 0 && dwSize != INVALID_FILE_SIZE && dwSize < 65536)
        {
            std::vector<char> buf(dwSize + 1, 0);
            DWORD dwRead = 0;
            if (::ReadFile(hFile, buf.data(), dwSize, &dwRead, NULL))
            {
                int unusedModule = m_nModuleVersion;
                ParseVersionBuffer(
                    buf.data(),
                    dwRead,
                    m_nServerVersion,
                    unusedModule,
                    &m_nNextVersion,
                    &m_vecSkipVersion);
            }
        }
        ::CloseHandle(hFile);
    }

    if (bDownloaded)
    {
        ::DeleteFile(downloadedCfg);
    }
    return (m_nServerVersion >= 0);
}

bool CDnPatchInfo::SaveVersionFile(int nVersion, int nModule)
{
    if (nModule <= 0)
    {
        int nFirstMod = DnFirstPatchInfo::GetInstance().GetLocalModuleVersion();
        nModule = (nFirstMod > 0) ? nFirstMod : nVersion;
    }

    char szBuf[256] = {};
    sprintf_s(szBuf, "Version %d\r\nModule %d", nVersion, nModule);
    const int len = static_cast<int>(strlen(szBuf));

    // Synchronize Resource00.pak\version.cfg first if Resource00.pak exists
    const CString resPakPath = m_strClientPath + _T("\\Resource00.pak");
    if (::GetFileAttributes(resPakPath) != INVALID_FILE_ATTRIBUTES)
    {
        CStringA resPakPathA(resPakPath);
        CEtPackingFile pak;
        if (!pak.OpenFileSystem(resPakPathA, false))
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Save Version File Failed: cannot open Resource00.pak!"));
            return false;
        }
        bool added = pak.AddFile("\\version.cfg", szBuf, len);
        pak.CloseFileSystem();
        if (!added)
        {
            LogWnd::Log(LogWnd::LogLevel::Error, _T("Save Version File Failed: cannot update Resource00.pak\\version.cfg!"));
            return false;
        }
    }

    const CString versionCfgPath = m_strClientPath + _T("\\Version.cfg");
    DWORD dwAttr = ::GetFileAttributes(versionCfgPath);
    if (dwAttr != INVALID_FILE_ATTRIBUTES && (dwAttr & FILE_ATTRIBUTE_READONLY))
    {
        ::SetFileAttributes(versionCfgPath, dwAttr & ~FILE_ATTRIBUTE_READONLY);
    }

    HANDLE hFile = ::CreateFile(versionCfgPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        LogWnd::Log(LogWnd::LogLevel::Error, _T("Save Version File Failed!"));
        return false;
    }

    DWORD dwWritten = 0;
    BOOL ok = ::WriteFile(hFile, szBuf, static_cast<DWORD>(len), &dwWritten, NULL);
    ::CloseHandle(hFile);

    if (!ok || dwWritten != static_cast<DWORD>(len))
    {
        return false;
    }

    m_nClientVersion = nVersion;
    m_nModuleVersion = nModule;
    DnFirstPatchInfo::GetInstance().SetLocalModuleVersion(nModule);
    return true;
}

bool CDnPatchInfo::Is64BitOS()
{
#if defined(_WIN64)
    return true;
#else
    typedef BOOL(WINAPI* LPFN_ISWOW64PROCESS)(HANDLE, PBOOL);
    LPFN_ISWOW64PROCESS fnIsWow64Process = reinterpret_cast<LPFN_ISWOW64PROCESS>(
        ::GetProcAddress(::GetModuleHandle(_T("kernel32")), "IsWow64Process"));
    if (fnIsWow64Process != NULL)
    {
        BOOL bIsWow64 = FALSE;
        if (fnIsWow64Process(::GetCurrentProcess(), &bIsWow64) && bIsWow64)
        {
            return true;
        }
    }
    return false;
#endif
}

CString CDnPatchInfo::GetGameLaunchParameters(bool bUseDx11) const
{
    CString portText = m_strLoginPortList;
    if (portText.IsEmpty())
    {
        portText.Format(_T("%u"), static_cast<unsigned>(m_wLoginPort));
    }

    CString optionParams;
    optionParams.Format(
        _T("/ip:%s /port:%s /Lver:%d /use_packing /patchver:%d /patchurl:%s"),
        static_cast<const TCHAR*>(m_strLoginIp),
        static_cast<const TCHAR*>(portText),
        kLauncherVersion,
        m_nClientVersion,
        static_cast<const TCHAR*>(m_strPatchUrl));

    if (m_strPassThroughArgs.IsEmpty())
    {
        optionParams += _T(" /stand_alone");
    }

    if (bUseDx11)
    {
        optionParams += _T(" /bgfx");
    }

    if (!m_strPassThroughArgs.IsEmpty())
    {
        CString total;
        total.Format(_T("%s %s"),
            static_cast<const TCHAR*>(m_strPassThroughArgs),
            static_cast<const TCHAR*>(optionParams));
        return total;
    }

    return optionParams;
}

CString CDnPatchInfo::GetAutoUpdateParameters() const
{
    // Reconstructed from DNLauncher.exe 0x00420ce0..0x00420ea0 ("%s|%s|%d-%d" at 0x004b3904)
    // Ensure trailing backslash on client path so DnAutoUpdate.exe formats "<dir>\Patch00000XXX.pak"
    const CString patchUrl   = EnsureTrailingSlash(m_strPatchUrl);
    const CString clientPath = EnsureTrailingBackslash(m_strClientPath);

    CString params;
    params.Format(
        _T("%s|%s|%d-%d"),
        static_cast<const TCHAR*>(patchUrl),
        static_cast<const TCHAR*>(clientPath),
        m_nServerVersion + 1,
        m_nNextVersion);
    return params;
}

// ---------------------------------------------------------------------------
// DnFirstPatchInfo implementation (0x00404100..0x004045CF)
// ---------------------------------------------------------------------------
DnFirstPatchInfo& DnFirstPatchInfo::GetInstance()
{
    static DnFirstPatchInfo s_instance;
    return s_instance;
}

DnFirstPatchInfo::DnFirstPatchInfo()
    : m_nLocalModuleVersion(0)
    , m_nServerModuleVersion(0)
    , m_bPatchChanged(FALSE)
    , m_nFirstPatchStatus(0)
    , m_nFirstPatchProcess(3)
{
}

DnFirstPatchInfo::~DnFirstPatchInfo()
{
}

void DnFirstPatchInfo::Reset()
{
    m_strPatchUrl.Empty();
    m_strBaseDir.Empty();
    m_vecDeleteList.clear();
    m_vecCopyList.clear();
    m_nLocalModuleVersion  = 0;
    m_nServerModuleVersion = 0;
    m_bPatchChanged        = FALSE;
    m_nFirstPatchStatus    = 0;
    m_nFirstPatchProcess   = 3;
}
