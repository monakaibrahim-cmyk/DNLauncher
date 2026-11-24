#include "EtFileSystem.h"

#include "zlib.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>

namespace
{
    std::string TrimAndLowerString(const char* szInput)
    {
        if (!szInput)
        {
            return std::string();
        }
        std::string str(szInput);
        // Trim leading and trailing ASCII whitespace matching 0x00424A50
        size_t start = str.find_first_not_of(" \t\r\n");
        if (start == std::string::npos)
        {
            return std::string();
        }
        size_t end = str.find_last_not_of(" \t\r\n");
        str = str.substr(start, end - start + 1);

        for (size_t i = 0; i < str.size(); ++i)
        {
            str[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(str[i])));
        }
        return str;
    }

    DWORD ComputeSeedIndex(const void* pCompData, DWORD dwCompSize)
    {
        DWORD dwSeedKey = 0;
        if (pCompData != nullptr && dwCompSize >= sizeof(DWORD))
        {
            std::memcpy(&dwSeedKey, pCompData, sizeof(DWORD));
        }
        return dwSeedKey % ET_SEED_CNT;
    }
}

CEtFileHandle::CEtFileHandle()
    : m_pData(nullptr)
    , m_dwReadOffset(0)
{
    std::memset(&m_FileInfo, 0, sizeof(m_FileInfo));
}

CEtFileHandle::~CEtFileHandle()
{
    if (m_pData)
    {
        delete[] m_pData;
        m_pData = nullptr;
    }
}

int CEtFileHandle::Read(void* pBuffer, int nSize)
{
    if (!m_pData || !pBuffer || nSize <= 0)
    {
        return 0;
    }

    if (m_dwReadOffset >= m_FileInfo.dwOriginalSize)
    {
        return 0;
    }

    DWORD dwRemain = m_FileInfo.dwOriginalSize - m_dwReadOffset;
    DWORD dwToRead = static_cast<DWORD>(nSize);
    if (dwToRead > dwRemain)
    {
        dwToRead = dwRemain;
    }

    std::memcpy(pBuffer, m_pData + m_dwReadOffset, dwToRead);
    m_dwReadOffset += dwToRead;
    return static_cast<int>(dwToRead);
}

bool CEtFileHandle::ExportFile(const char* szFileName) const
{
    const char* szTarget = (szFileName && szFileName[0] != '\0') ? szFileName : m_FileInfo.szFileName;
    if (!szTarget || szTarget[0] == '\0' || (!m_pData && m_FileInfo.dwOriginalSize > 0))
    {
        return false;
    }

    DWORD dwAttr = ::GetFileAttributesA(szTarget);
    if (dwAttr != INVALID_FILE_ATTRIBUTES && (dwAttr & FILE_ATTRIBUTE_READONLY))
    {
        ::SetFileAttributesA(szTarget, dwAttr & ~FILE_ATTRIBUTE_READONLY);
    }

    FILE* fp = nullptr;
    if (fopen_s(&fp, szTarget, "wb") != 0 || !fp)
    {
        return false;
    }

    DWORD dwWriteSize = m_FileInfo.dwOriginalSize;
    size_t written = (dwWriteSize > 0) ? std::fwrite(m_pData, 1, dwWriteSize, fp) : 0;
    std::fclose(fp);
    return written == dwWriteSize;
}

CEtPackingFile::CEtPackingFile()
    : m_bReadOnly(false)
    , m_hFile(INVALID_HANDLE_VALUE)
    , m_pLog(nullptr)
{
    std::memset(&m_Header, 0, sizeof(m_Header));
    std::memset(m_szCurDir, 0, sizeof(m_szCurDir));
    strcpy_s(m_szCurDir, sizeof(m_szCurDir), "\\");
}

CEtPackingFile::~CEtPackingFile()
{
    CloseFileSystem();
}

__int64 CEtPackingFile::GetHashCode(const char* pString)
{
    if (!pString)
    {
        return 0;
    }

    std::string trimmed = TrimAndLowerString(pString);
    if (trimmed.empty())
    {
        return 0;
    }

    __int64 nHashCode = 0;
    __int64 nTemp     = 0;
    __int64 nTemp2    = 0;

    // Exact polynomial/XOR fold from DNLauncher.exe @ 0x004261F0
    const __int64 kPrime = 0x00FFFFFFFFFFFFFFFDLL;
    for (size_t i = 0; i < trimmed.size(); ++i)
    {
        __int64 ch = static_cast<__int64>(static_cast<signed char>(trimmed[i]));
        ch *= ch;
        nHashCode += ch;
        nTemp = ((nTemp << 8) | ch) % kPrime;
        nTemp2 ^= ch;
    }

    return ((nTemp2 << 48) | nTemp) + nHashCode;
}

void CEtPackingFile::NormalizePath(const char* szInput, const char* szCurDir, char* szOut, size_t cchOut)
{
    if (!szOut || cchOut == 0)
    {
        return;
    }
    szOut[0] = '\0';
    if (!szInput)
    {
        return;
    }

    std::string combined;
    if (szInput[0] == '\\' || szInput[0] == '/')
    {
        combined = szInput;
    }
    else if (szCurDir && szCurDir[0] != '\0')
    {
        combined = szCurDir;
        if (combined.back() != '\\' && combined.back() != '/')
        {
            combined.push_back('\\');
        }
        combined += szInput;
    }
    else
    {
        combined = "\\";
        combined += szInput;
    }

    std::replace(combined.begin(), combined.end(), '/', '\\');
    std::string clean = TrimAndLowerString(combined.c_str());
    if (!clean.empty() && clean[0] != '\\')
    {
        clean.insert(clean.begin(), '\\');
    }
    strncpy_s(szOut, cchOut, clean.c_str(), _TRUNCATE);
}

bool CEtPackingFile::SeekFile(LONGLONG llOffset, DWORD dwMoveMethod) const
{
    if (m_hFile == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    LARGE_INTEGER li;
    li.QuadPart = llOffset;
    return ::SetFilePointerEx(m_hFile, li, nullptr, dwMoveMethod) != FALSE;
}

bool CEtPackingFile::ReadFileBytes(void* pBuffer, DWORD dwBytes) const
{
    if (m_hFile == INVALID_HANDLE_VALUE || (!pBuffer && dwBytes > 0))
    {
        return false;
    }
    if (dwBytes == 0)
    {
        return true;
    }
    DWORD dwRead = 0;
    return ::ReadFile(m_hFile, pBuffer, dwBytes, &dwRead, nullptr) != FALSE && dwRead == dwBytes;
}

bool CEtPackingFile::WriteFileBytes(const void* pBuffer, DWORD dwBytes) const
{
    if (m_hFile == INVALID_HANDLE_VALUE || (!pBuffer && dwBytes > 0))
    {
        return false;
    }
    if (dwBytes == 0)
    {
        return true;
    }
    DWORD dwWritten = 0;
    return ::WriteFile(m_hFile, pBuffer, dwBytes, &dwWritten, nullptr) != FALSE && dwWritten == dwBytes;
}

DWORD CEtPackingFile::GetFileSystemSize() const
{
    if (m_hFile == INVALID_HANDLE_VALUE)
    {
        return 0;
    }

    LARGE_INTEGER liSize = {};
    DWORD dwDiskSize = 0;
    if (::GetFileSizeEx(m_hFile, &liSize) && liSize.QuadPart >= 0)
    {
        dwDiskSize = (liSize.QuadPart > ULONG_MAX) ? ULONG_MAX : liSize.LowPart;
    }

    ULONGLONG ullLogical = static_cast<ULONGLONG>(m_Header.dwFileInfoOffset) +
                           static_cast<ULONGLONG>(m_vecFileInfo.size()) * sizeof(SPackingFileInfo);
    DWORD dwLogicalSize = (ullLogical > ULONG_MAX) ? ULONG_MAX : static_cast<DWORD>(ullLogical);
    return (dwLogicalSize > dwDiskSize) ? dwLogicalSize : dwDiskSize;
}

bool CEtPackingFile::OpenFileSystem(const char* szFileName, bool bReadOnly)
{
    CloseFileSystem();
    if (!szFileName || szFileName[0] == '\0')
    {
        return false;
    }

    DWORD dwAccess = bReadOnly ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    DWORD dwShare  = FILE_SHARE_READ;
    m_hFile = ::CreateFileA(szFileName, dwAccess, dwShare, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_hFile == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    m_bReadOnly = bReadOnly;
    if (!ReadFileBytes(&m_Header, sizeof(SPackingFileHeader)))
    {
        CloseFileSystem();
        return false;
    }

    if (std::strncmp(m_Header.szHeaderString, PACKING_FILE_HEADER_STRING, sizeof(m_Header.szHeaderString)) != 0)
    {
        CloseFileSystem();
        return false;
    }

    if (m_Header.nVersion < PACKING_FILE_NOCHECKSUM_VER || m_Header.nVersion > PACKING_FILE_VERSION)
    {
        CloseFileSystem();
        return false;
    }

    if (m_Header.nFileCount < 0)
    {
        CloseFileSystem();
        return false;
    }

    if (m_Header.nVersion > PACKING_FILE_NOCHECKSUM_VER)
    {
        // Reject incomplete/corrupt v11 archives whose header table was never finalized
        if (m_Header.bRequireHeaderWrite != 0)
        {
            CloseFileSystem();
            return false;
        }
        if (m_Header.nFileCount > 0 && !SeekFile(m_Header.dwFileInfoOffset, FILE_BEGIN))
        {
            CloseFileSystem();
            return false;
        }
    }
    else
    {
        // Version 10 archives do not store dwFileInfoOffset; seek backward from EOF
        LARGE_INTEGER liBack = {};
        LARGE_INTEGER liTablePos = {};
        liBack.QuadPart = -static_cast<LONGLONG>(m_Header.nFileCount) * static_cast<LONGLONG>(sizeof(SPackingFileInfo));
        if (!::SetFilePointerEx(m_hFile, liBack, &liTablePos, FILE_END) || liTablePos.QuadPart < static_cast<LONGLONG>(sizeof(SPackingFileHeader)))
        {
            CloseFileSystem();
            return false;
        }
        m_Header.dwFileInfoOffset = liTablePos.LowPart;
        m_Header.bRequireHeaderWrite = 0;
    }

    if (m_Header.nFileCount > 0)
    {
        m_vecFileInfo.resize(static_cast<size_t>(m_Header.nFileCount));
        DWORD dwTableBytes = static_cast<DWORD>(m_Header.nFileCount * sizeof(SPackingFileInfo));
        if (!ReadFileBytes(m_vecFileInfo.data(), dwTableBytes))
        {
            CloseFileSystem();
            return false;
        }

        for (size_t i = 0; i < m_vecFileInfo.size(); ++i)
        {
            if (m_vecFileInfo[i].dwCompressSize > m_vecFileInfo[i].dwAllocSize)
            {
                CloseFileSystem();
                return false;
            }
        }
    }

    RebuildMaps();
    strcpy_s(m_szCurDir, sizeof(m_szCurDir), "\\");
    return true;
}

bool CEtPackingFile::NewFileSystem(const char* szFileName)
{
    CloseFileSystem();
    if (!szFileName || szFileName[0] == '\0')
    {
        return false;
    }

    m_hFile = ::CreateFileA(
        szFileName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_hFile == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    m_bReadOnly = false;
    std::memset(&m_Header, 0, sizeof(m_Header));
    strcpy_s(m_Header.szHeaderString, sizeof(m_Header.szHeaderString), PACKING_FILE_HEADER_STRING);
    m_Header.nVersion            = PACKING_FILE_VERSION;
    m_Header.nFileCount          = 0;
    m_Header.dwFileInfoOffset    = PACKING_FILE_HEADER_PAD_END;
    m_Header.bRequireHeaderWrite = 0;

    BYTE padBlock[PACKING_FILE_HEADER_PAD_END] = {};
    std::memcpy(padBlock, &m_Header, sizeof(SPackingFileHeader));
    if (!WriteFileBytes(padBlock, sizeof(padBlock)))
    {
        CloseFileSystem();
        return false;
    }

    strcpy_s(m_szCurDir, sizeof(m_szCurDir), "\\");
    return true;
}

bool CEtPackingFile::WriteReserveFileInfo()
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly)
    {
        return false;
    }

    if (!m_Header.bRequireHeaderWrite && m_Header.nFileCount == static_cast<int>(m_vecFileInfo.size()))
    {
        return true;
    }

    if (m_Header.nVersion <= PACKING_FILE_NOCHECKSUM_VER)
    {
        m_Header.nVersion = PACKING_FILE_VERSION;
    }

    m_Header.nFileCount = static_cast<int>(m_vecFileInfo.size());

    if (!m_vecFileInfo.empty())
    {
        if (!SeekFile(m_Header.dwFileInfoOffset, FILE_BEGIN))
        {
            return false;
        }
        if (!WriteFileBytes(
                m_vecFileInfo.data(),
                static_cast<DWORD>(m_vecFileInfo.size() * sizeof(SPackingFileInfo))))
        {
            return false;
        }
    }

    m_Header.bRequireHeaderWrite = 0;
    if (!SeekFile(0, FILE_BEGIN) || !WriteFileBytes(&m_Header, sizeof(SPackingFileHeader)))
    {
        return false;
    }

    return true;
}

void CEtPackingFile::CloseFileSystem()
{
    if (m_hFile != INVALID_HANDLE_VALUE && !m_bReadOnly)
    {
        int nVecCount = static_cast<int>(m_vecFileInfo.size());
        if (m_Header.nFileCount != nVecCount || m_Header.bRequireHeaderWrite)
        {
            m_Header.bRequireHeaderWrite = 1;
            WriteReserveFileInfo();
        }
    }

    if (m_hFile != INVALID_HANDLE_VALUE)
    {
        ::CloseHandle(m_hFile);
        m_hFile = INVALID_HANDLE_VALUE;
    }

    m_vecFileInfo.clear();
    m_mapFileIndex.clear();
    std::memset(&m_Header, 0, sizeof(m_Header));
    m_bReadOnly = false;
    strcpy_s(m_szCurDir, sizeof(m_szCurDir), "\\");
}

void CEtPackingFile::InsertFileMap(int nVecIndex)
{
    if (nVecIndex < 0 || nVecIndex >= static_cast<int>(m_vecFileInfo.size()))
    {
        return;
    }
    const SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(nVecIndex)];
    if (info.dwCompressSize == 0 || info.szFileName[0] == '\0')
    {
        return;
    }

    char szNormalized[260] = {};
    NormalizePath(info.szFileName, "\\", szNormalized, sizeof(szNormalized));
    if (szNormalized[0] == '\0')
    {
        return;
    }

    __int64 nHash = GetHashCode(szNormalized);
    m_mapFileIndex.insert(std::make_pair(nHash, nVecIndex));
}

void CEtPackingFile::EraseFileMap(int nVecIndex)
{
    if (nVecIndex < 0 || nVecIndex >= static_cast<int>(m_vecFileInfo.size()))
    {
        return;
    }

    const SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(nVecIndex)];
    if (info.szFileName[0] != '\0')
    {
        char szNormalized[260] = {};
        NormalizePath(info.szFileName, "\\", szNormalized, sizeof(szNormalized));
        if (szNormalized[0] != '\0')
        {
            __int64 nHash = GetHashCode(szNormalized);
            auto range = m_mapFileIndex.equal_range(nHash);
            for (auto it = range.first; it != range.second; ++it)
            {
                if (it->second == nVecIndex)
                {
                    m_mapFileIndex.erase(it);
                    return;
                }
            }
        }
    }

    for (auto it = m_mapFileIndex.begin(); it != m_mapFileIndex.end(); ++it)
    {
        if (it->second == nVecIndex)
        {
            m_mapFileIndex.erase(it);
            return;
        }
    }
}

void CEtPackingFile::RebuildMaps()
{
    m_mapFileIndex.clear();
    for (int i = 0; i < static_cast<int>(m_vecFileInfo.size()); ++i)
    {
        InsertFileMap(i);
    }
}

int CEtPackingFile::FindFile(const char* szFileName) const
{
    if (m_hFile == INVALID_HANDLE_VALUE || !szFileName)
    {
        return -1;
    }

    char szNormalized[260] = {};
    NormalizePath(szFileName, m_szCurDir, szNormalized, sizeof(szNormalized));
    if (szNormalized[0] == '\0')
    {
        return -1;
    }

    __int64 nHash = GetHashCode(szNormalized);
    auto range = m_mapFileIndex.equal_range(nHash);
    for (auto it = range.first; it != range.second; ++it)
    {
        int idx = it->second;
        if (idx >= 0 && idx < static_cast<int>(m_vecFileInfo.size()))
        {
            const SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(idx)];
            if (info.dwCompressSize == 0)
            {
                continue;
            }
            char szEntryNorm[260] = {};
            NormalizePath(info.szFileName, "\\", szEntryNorm, sizeof(szEntryNorm));
            if (_stricmp(szEntryNorm, szNormalized) == 0)
            {
                return idx;
            }
        }
    }
    return -1;
}

const SPackingFileInfo* CEtPackingFile::GetFileInfo(int nIndex) const
{
    if (nIndex < 0 || nIndex >= static_cast<int>(m_vecFileInfo.size()))
    {
        return nullptr;
    }
    return &m_vecFileInfo[static_cast<size_t>(nIndex)];
}

int CEtPackingFile::FindSuitableEmptySpace(DWORD dwNeedSize) const
{
    int nMinAllocIndex = -1;
    DWORD dwMinAllocSize = ULONG_MAX;

    for (int i = 0; i < static_cast<int>(m_vecFileInfo.size()); ++i)
    {
        const SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(i)];
        if (info.dwCompressSize != 0)
        {
            continue;
        }
        if (info.dwAllocSize < dwNeedSize)
        {
            continue;
        }
        if (info.dwAllocSize == dwNeedSize)
        {
            return i;
        }
        if (static_cast<float>(info.dwAllocSize) * 0.8f > static_cast<float>(dwNeedSize))
        {
            continue;
        }
        if (info.dwAllocSize < dwMinAllocSize)
        {
            dwMinAllocSize = info.dwAllocSize;
            nMinAllocIndex = i;
        }
    }

    return nMinAllocIndex;
}

int CEtPackingFile::FindUnusedFileInfo(DWORD dwNeedSize) const
{
    return FindSuitableEmptySpace(dwNeedSize);
}

CEtFileHandle* CEtPackingFile::OpenFile(const char* szFileName, bool bOnlyCompressData)
{
    if (m_hFile == INVALID_HANDLE_VALUE)
    {
        return nullptr;
    }

    int nIndex = FindFile(szFileName);
    if (nIndex < 0)
    {
        return nullptr;
    }

    const SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(nIndex)];
    if (info.dwCompressSize == 0 || !SeekFile(info.dwOffset, FILE_BEGIN))
    {
        return nullptr;
    }

    char* pCompBuf = new char[info.dwCompressSize];
    if (!ReadFileBytes(pCompBuf, info.dwCompressSize))
    {
        delete[] pCompBuf;
        return nullptr;
    }

    char* pOutBuf = pCompBuf;
    if (!bOnlyCompressData)
    {
        uLongf destLen = info.dwOriginalSize;
        pOutBuf = new char[destLen > 0 ? destLen : 1];
        int zret = ::uncompress(
            reinterpret_cast<Bytef*>(pOutBuf),
            &destLen,
            reinterpret_cast<const Bytef*>(pCompBuf),
            info.dwCompressSize);
        delete[] pCompBuf;
        if (zret != Z_OK)
        {
            delete[] pOutBuf;
            return nullptr;
        }
    }

    CEtFileHandle* pHandle = new CEtFileHandle();
    pHandle->m_FileInfo     = info;
    pHandle->m_pData        = pOutBuf;
    pHandle->m_dwReadOffset = 0;
    return pHandle;
}

CEtFileHandle* CEtPackingFile::OpenOnlyCompressFile(const char* szFileName)
{
    return OpenFile(szFileName, true);
}

bool CEtPackingFile::AddFile(const char* szFileName, const void* pData, int nSize)
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly || !szFileName || (!pData && nSize > 0) || nSize < 0)
    {
        return false;
    }

    // Skip 0-byte files so dwOriginalSize==0 never collides with removed-slot sentinels
    if (nSize == 0)
    {
        return true;
    }

    uLongf compSize = ::compressBound(static_cast<uLong>(nSize));
    std::vector<char> compBuf(compSize > 0 ? compSize : 16);
    int zret = ::compress2(
        reinterpret_cast<Bytef*>(compBuf.data()),
        &compSize,
        reinterpret_cast<const Bytef*>(pData),
        static_cast<uLong>(nSize),
        Z_BEST_SPEED);
    if (zret != Z_OK || compSize == 0)
    {
        return false;
    }

    char szNormalized[260] = {};
    NormalizePath(szFileName, m_szCurDir, szNormalized, sizeof(szNormalized));
    if (szNormalized[0] == '\0')
    {
        return false;
    }

    if (FindFile(szNormalized) != -1)
    {
        Remove(szNormalized);
    }

    const DWORD dwSeedValue = ComputeSeedIndex(compBuf.data(), static_cast<DWORD>(compSize));

    int nSlot = FindSuitableEmptySpace(static_cast<DWORD>(compSize));
    if (nSlot == -1)
    {
        SPackingFileInfo info = {};
        strncpy_s(info.szFileName, sizeof(info.szFileName), szNormalized, _TRUNCATE);
        info.dwCompressSize = static_cast<DWORD>(compSize);
        info.dwOriginalSize = static_cast<DWORD>(nSize);
        info.dwAllocSize    = static_cast<DWORD>(compSize);
        info.dwOffset       = m_Header.dwFileInfoOffset;
        info.dwSeedValue    = dwSeedValue;
        info.dwChecksum     = 0;

        m_vecFileInfo.push_back(info);
        nSlot = static_cast<int>(m_vecFileInfo.size()) - 1;

        if (!SeekFile(info.dwOffset, FILE_BEGIN) || !WriteFileBytes(compBuf.data(), static_cast<DWORD>(compSize)))
        {
            m_vecFileInfo.pop_back();
            return false;
        }

        LARGE_INTEGER endPos = {};
        LARGE_INTEGER zero = {};
        ::SetFilePointerEx(m_hFile, zero, &endPos, FILE_CURRENT);
        m_Header.dwFileInfoOffset = endPos.LowPart;
        m_Header.bRequireHeaderWrite = 1;
        m_Header.nFileCount = static_cast<int>(m_vecFileInfo.size());
        if (SeekFile(0, FILE_BEGIN))
        {
            WriteFileBytes(&m_Header, sizeof(SPackingFileHeader));
        }
    }
    else
    {
        SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(nSlot)];
        strncpy_s(info.szFileName, sizeof(info.szFileName), szNormalized, _TRUNCATE);
        info.dwCompressSize = static_cast<DWORD>(compSize);
        info.dwOriginalSize = static_cast<DWORD>(nSize);
        info.dwSeedValue    = dwSeedValue;
        info.dwChecksum     = 0;

        if (!SeekFile(info.dwOffset, FILE_BEGIN) || !WriteFileBytes(compBuf.data(), static_cast<DWORD>(compSize)))
        {
            info.dwCompressSize = 0;
            info.dwOriginalSize = 0;
            return false;
        }

        if (!m_Header.bRequireHeaderWrite)
        {
            LONGLONG tableEntryOffset = static_cast<LONGLONG>(m_Header.dwFileInfoOffset) +
                                        static_cast<LONGLONG>(nSlot) * sizeof(SPackingFileInfo);
            if (SeekFile(tableEntryOffset, FILE_BEGIN))
            {
                WriteFileBytes(&info, sizeof(SPackingFileInfo));
            }
        }
    }

    InsertFileMap(nSlot);
    return true;
}

bool CEtPackingFile::AddFile(const char* szFileName, const char* szSrcFilePath)
{
    if (!szSrcFilePath || szSrcFilePath[0] == '\0')
    {
        return false;
    }

    FILE* fp = nullptr;
    if (fopen_s(&fp, szSrcFilePath, "rb") != 0 || !fp)
    {
        return false;
    }

    std::fseek(fp, 0, SEEK_END);
    long fileSize = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (fileSize < 0)
    {
        std::fclose(fp);
        return false;
    }

    std::vector<char> rawData(static_cast<size_t>(fileSize > 0 ? fileSize : 1));
    size_t nRead = (fileSize > 0) ? std::fread(rawData.data(), 1, static_cast<size_t>(fileSize), fp) : 0;
    std::fclose(fp);
    if (static_cast<long>(nRead) != fileSize)
    {
        return false;
    }

    return AddFile(szFileName, rawData.data(), static_cast<int>(fileSize));
}

void CEtPackingFile::MarkEntryRemoved(int nIndex)
{
    if (nIndex < 0 || nIndex >= static_cast<int>(m_vecFileInfo.size()))
    {
        return;
    }

    EraseFileMap(nIndex);

    SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(nIndex)];
    info.dwCompressSize = 0;
    info.dwOriginalSize = 0;

    // Only patch the table slot in-place when dwFileInfoOffset still points to the on-disk table;
    // when bRequireHeaderWrite is set, dwFileInfoOffset has advanced into the payload area and
    // the full table will be written atomically by WriteReserveFileInfo() / CloseFileSystem().
    if (!m_Header.bRequireHeaderWrite)
    {
        LONGLONG tableEntryOffset = static_cast<LONGLONG>(m_Header.dwFileInfoOffset) +
                                    static_cast<LONGLONG>(nIndex) * sizeof(SPackingFileInfo);
        if (SeekFile(tableEntryOffset, FILE_BEGIN))
        {
            WriteFileBytes(&info, sizeof(SPackingFileInfo));
        }
    }
}

void CEtPackingFile::RemoveFileInfo(int nFileIndex)
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly)
    {
        return;
    }
    MarkEntryRemoved(nFileIndex);
}

bool CEtPackingFile::Remove(const char* szFileName)
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly || !szFileName)
    {
        return false;
    }

    char szNormalized[260] = {};
    NormalizePath(szFileName, m_szCurDir, szNormalized, sizeof(szNormalized));
    int nIndex = FindFile(szNormalized);
    if (nIndex == -1)
    {
        return false;
    }

    MarkEntryRemoved(nIndex);
    return true;
}

int CEtPackingFile::ReservePatchFile(const SPackingFileInfo* pFileInfo)
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly || !pFileInfo ||
        pFileInfo->dwOriginalSize == 0 || pFileInfo->dwCompressSize == 0)
    {
        return -1;
    }

    SPackingFileInfo info = *pFileInfo;
    char szNormalized[260] = {};
    NormalizePath(pFileInfo->szFileName, "\\", szNormalized, sizeof(szNormalized));
    if (szNormalized[0] == '\0')
    {
        return -1;
    }
    std::memset(info.szFileName, 0, sizeof(info.szFileName));
    strncpy_s(info.szFileName, sizeof(info.szFileName), szNormalized, _TRUNCATE);

    info.dwAllocSize = info.dwCompressSize;
    info.dwOffset    = m_Header.dwFileInfoOffset;
    if (info.dwSeedValue >= ET_SEED_CNT)
    {
        info.dwSeedValue = 0;
    }

    m_vecFileInfo.push_back(info);
    m_Header.dwFileInfoOffset += info.dwAllocSize;
    m_Header.bRequireHeaderWrite = 1;

    int nIndex = static_cast<int>(m_vecFileInfo.size()) - 1;
    InsertFileMap(nIndex);
    return nIndex;
}

int CEtPackingFile::ReservePatchFile(CEtFileHandle* pFile)
{
    if (!pFile)
    {
        return -1;
    }
    return ReservePatchFile(&pFile->m_FileInfo);
}

bool CEtPackingFile::PatchFileIndex(CEtFileHandle* pFileHandle, int nFileIndex, bool bSaveFileInfo)
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly || !pFileHandle)
    {
        return false;
    }
    if (nFileIndex < 0 || nFileIndex >= static_cast<int>(m_vecFileInfo.size()))
    {
        return false;
    }
    if (pFileHandle->m_FileInfo.dwOriginalSize == 0)
    {
        return true;
    }
    if (pFileHandle->m_FileInfo.dwCompressSize == 0 || !pFileHandle->m_pData)
    {
        return false;
    }
    if (pFileHandle->m_FileInfo.dwCompressSize > m_vecFileInfo[static_cast<size_t>(nFileIndex)].dwAllocSize)
    {
        return false;
    }

    if (bSaveFileInfo)
    {
        EraseFileMap(nFileIndex);

        char szNormalized[260] = {};
        NormalizePath(pFileHandle->m_FileInfo.szFileName, "\\", szNormalized, sizeof(szNormalized));
        if (szNormalized[0] == '\0')
        {
            return false;
        }

        SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(nFileIndex)];
        std::memset(info.szFileName, 0, sizeof(info.szFileName));
        strncpy_s(info.szFileName, sizeof(info.szFileName), szNormalized, _TRUNCATE);
        info.dwCompressSize = pFileHandle->m_FileInfo.dwCompressSize;
        info.dwOriginalSize = pFileHandle->m_FileInfo.dwOriginalSize;
        info.dwSeedValue    = (pFileHandle->m_FileInfo.dwSeedValue < ET_SEED_CNT)
            ? pFileHandle->m_FileInfo.dwSeedValue
            : ComputeSeedIndex(pFileHandle->m_pData, pFileHandle->m_FileInfo.dwCompressSize);
        info.dwChecksum     = pFileHandle->m_FileInfo.dwChecksum;

        InsertFileMap(nFileIndex);
    }

    const SPackingFileInfo& slot = m_vecFileInfo[static_cast<size_t>(nFileIndex)];
    if (!SeekFile(slot.dwOffset, FILE_BEGIN) ||
        !WriteFileBytes(pFileHandle->m_pData, pFileHandle->m_FileInfo.dwCompressSize))
    {
        return false;
    }

    if (!m_Header.bRequireHeaderWrite)
    {
        LONGLONG tableEntryOffset = static_cast<LONGLONG>(m_Header.dwFileInfoOffset) +
                                    static_cast<LONGLONG>(nFileIndex) * sizeof(SPackingFileInfo);
        if (!SeekFile(tableEntryOffset, FILE_BEGIN) || !WriteFileBytes(&slot, sizeof(SPackingFileInfo)))
        {
            return false;
        }
    }

    return true;
}

bool CEtPackingFile::PatchFileData(int nFileIndex, DWORD dwOffset, const void* pData, int nSize)
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly || !pData || nSize <= 0)
    {
        return false;
    }
    if (nFileIndex < 0 || nFileIndex >= static_cast<int>(m_vecFileInfo.size()))
    {
        return false;
    }

    const SPackingFileInfo& info = m_vecFileInfo[static_cast<size_t>(nFileIndex)];
    if (dwOffset + static_cast<DWORD>(nSize) > info.dwAllocSize)
    {
        return false;
    }

    if (!SeekFile(static_cast<LONGLONG>(info.dwOffset) + dwOffset, FILE_BEGIN))
    {
        return false;
    }

    if (!WriteFileBytes(pData, static_cast<DWORD>(nSize)))
    {
        return false;
    }

    m_Header.bRequireHeaderWrite = 1;
    return true;
}

bool CEtPackingFile::CancelReservePatchFile(int nFileIndex)
{
    if (m_hFile == INVALID_HANDLE_VALUE || m_bReadOnly)
    {
        return false;
    }
    if (nFileIndex < 0 || nFileIndex >= static_cast<int>(m_vecFileInfo.size()))
    {
        return false;
    }

    MarkEntryRemoved(nFileIndex);
    return true;
}

void CEtPackingFile::ChangeDir(const char* szDir)
{
    if (!szDir || szDir[0] == '\0')
    {
        strcpy_s(m_szCurDir, sizeof(m_szCurDir), "\\");
        return;
    }

    std::string dir(szDir);
    std::replace(dir.begin(), dir.end(), '/', '\\');
    if (dir[0] != '\\')
    {
        dir.insert(dir.begin(), '\\');
    }
    if (dir.back() != '\\')
    {
        dir.push_back('\\');
    }
    strncpy_s(m_szCurDir, sizeof(m_szCurDir), dir.c_str(), _TRUNCATE);
}
