#include "te-sdk.h"
#include <utility>
#include <d3d9.h>
#include <Psapi.h>
#include <map>
#include <mutex>

#pragma comment(lib, "Psapi.lib")

// Structure to store captured bytes for any address
struct CapturedMemory {
    BYTE bytes[256];  // Store up to 256 bytes
    UINT16 count;
    bool isValid;
};

// Clean executable mapping (generic for both GTA SA and SAMP)
struct CleanExecutableMapping {
    HANDLE hFile;
    HANDLE hMapping;
    LPVOID pMappedView;
    DWORD fileSize;
    bool isValid;
};

// GTA SA base address ranges
static const UINT32 GTA_BASE_START = 0x400000;
static const UINT32 GTA_BASE_END = 0x856E00;

// SAMP.dll max offset check (from decompiled code)
static const UINT32 SAMP_MAX_OFFSET = 0xC3500;

// GTA SA model pool addresses
static const UINT32 GTA_MODEL_POOL_ARRAY = 0xA9B0C8;  // Array of model pointers
static const UINT32 GTA_MAX_MODEL_ID = 0x4E20;         // 20000 in decimal

HMODULE g_sampModule = nullptr;
UINT32 g_sampBase = 0;
UINT32 g_sampSize = 0;
bool g_initialized = false;

// Clean executable mappings
static CleanExecutableMapping g_cleanGtaMapping = { nullptr, nullptr, nullptr, 0, false };
static CleanExecutableMapping g_cleanSampMapping = { nullptr, nullptr, nullptr, 0, false };

// Dynamic cache for captured memory at any address
static std::map<UINT32, CapturedMemory> g_capturedMemoryCache;
static std::mutex g_cacheMutex;

// Safe memory copy with SEH
bool SafeMemCopy(void* dest, const void* src, size_t size)
{
    __try
    {
        memcpy(dest, src, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Safe memory read with SEH
bool SafeReadByte(UINT32 address, BYTE& value)
{
    __try
    {
        value = *reinterpret_cast<BYTE*>(address);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Safe DWORD read
bool SafeReadDword(UINT32 address, UINT32& value)
{
    __try
    {
        value = *reinterpret_cast<UINT32*>(address);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Get module name from address
bool GetModuleNameFromAddress(UINT32 address, char* moduleName, size_t moduleNameSize)
{
    if (!moduleName || moduleNameSize == 0)
        return false;

    // Initialize to empty
    moduleName[0] = '\0';

    HMODULE hModule = nullptr;
    MEMORY_BASIC_INFORMATION mbi;

    // First, query the memory region
    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == 0)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] VirtualQuery failed for address 0x%X (Error: %d)", address, GetLastError());
        return false;
    }

    // Check if the memory is committed and has an allocation base
    if (mbi.State != MEM_COMMIT || !mbi.AllocationBase)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Memory at 0x%X is not committed or has no allocation base", address);
        return false;
    }

    // Try to get module handle from the allocation base
    hModule = reinterpret_cast<HMODULE>(mbi.AllocationBase);

    // Verify this is actually a valid module
    char tempPath[MAX_PATH] = { 0 };
    if (GetModuleFileNameA(hModule, tempPath, MAX_PATH) == 0)
    {
        // Fallback: try GetModuleHandleExA
        if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(address),
            &hModule))
        {
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to get module handle for address 0x%X (Error: %d)", address, GetLastError());
            return false;
        }

        // Try again with the new handle
        if (GetModuleFileNameA(hModule, tempPath, MAX_PATH) == 0)
        {
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] GetModuleFileNameA failed for address 0x%X (Error: %d)", address, GetLastError());
            return false;
        }
    }

    // Copy to output buffer
    strncpy_s(moduleName, moduleNameSize, tempPath, _TRUNCATE);

    // Extract just the filename from the full path
    char* lastSlash = strrchr(moduleName, '\\');
    if (lastSlash)
    {
        memmove(moduleName, lastSlash + 1, strlen(lastSlash + 1) + 1);
    }

    te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Resolved address 0x%X to module: %s", address, moduleName);

    return moduleName[0] != '\0';
}

// Check if module is .asi file
bool IsAsiModule(const char* moduleName)
{
    if (!moduleName) return false;

    size_t len = strlen(moduleName);
    if (len < 4) return false;

    const char* extension = moduleName + len - 4;
    return (_stricmp(extension, ".asi") == 0);
}

// Initialize clean GTA SA executable mapping
bool InitCleanGtaMapping()
{
    if (g_cleanGtaMapping.isValid)
        return true;

    // Get current module path
    char currentPath[MAX_PATH];
    if (!GetModuleFileNameA(nullptr, currentPath, MAX_PATH))
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to get current module path");
        return false;
    }

    // Extract directory
    char* lastSlash = strrchr(currentPath, '\\');
    if (lastSlash)
        *(lastSlash + 1) = '\0';

    // Append gta_sa.exe
    strcat_s(currentPath, "gta_sa.exe");

    te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Loading clean GTA SA executable from: %s", currentPath);

    // Open file
    g_cleanGtaMapping.hFile = CreateFileA(
        currentPath,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );

    if (g_cleanGtaMapping.hFile == INVALID_HANDLE_VALUE)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to open gta_sa.exe (Error: %d)", GetLastError());
        return false;
    }

    g_cleanGtaMapping.fileSize = GetFileSize(g_cleanGtaMapping.hFile, nullptr);

    // Create file mapping
    g_cleanGtaMapping.hMapping = CreateFileMappingA(
        g_cleanGtaMapping.hFile,
        nullptr,
        PAGE_READONLY,
        0,
        0,
        nullptr
    );

    if (!g_cleanGtaMapping.hMapping)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to create file mapping (Error: %d)", GetLastError());
        CloseHandle(g_cleanGtaMapping.hFile);
        return false;
    }

    // Map view of file
    g_cleanGtaMapping.pMappedView = MapViewOfFile(
        g_cleanGtaMapping.hMapping,
        FILE_MAP_READ,
        0,
        0,
        0
    );

    if (!g_cleanGtaMapping.pMappedView)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to map view of file (Error: %d)", GetLastError());
        CloseHandle(g_cleanGtaMapping.hMapping);
        CloseHandle(g_cleanGtaMapping.hFile);
        return false;
    }

    g_cleanGtaMapping.isValid = true;
    te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Clean GTA SA executable mapped successfully (Size: 0x%X bytes)", g_cleanGtaMapping.fileSize);

    return true;
}

// Initialize clean SAMP.dll mapping
bool InitCleanSampMapping()
{
    if (g_cleanSampMapping.isValid)
        return true;

    // Get current module path
    char currentPath[MAX_PATH];
    if (!GetModuleFileNameA(nullptr, currentPath, MAX_PATH))
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to get current module path");
        return false;
    }

    // Extract directory
    char* lastSlash = strrchr(currentPath, '\\');
    if (lastSlash)
        *(lastSlash + 1) = '\0';

    // Append samp.dll
    strcat_s(currentPath, "samp.dll");

    te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Loading clean SAMP.dll from: %s", currentPath);

    // Open file
    g_cleanSampMapping.hFile = CreateFileA(
        currentPath,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );

    if (g_cleanSampMapping.hFile == INVALID_HANDLE_VALUE)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to open samp.dll (Error: %d)", GetLastError());
        return false;
    }

    g_cleanSampMapping.fileSize = GetFileSize(g_cleanSampMapping.hFile, nullptr);

    // Create file mapping
    g_cleanSampMapping.hMapping = CreateFileMappingA(
        g_cleanSampMapping.hFile,
        nullptr,
        PAGE_READONLY,
        0,
        0,
        nullptr
    );

    if (!g_cleanSampMapping.hMapping)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to create file mapping (Error: %d)", GetLastError());
        CloseHandle(g_cleanSampMapping.hFile);
        return false;
    }

    // Map view of file
    g_cleanSampMapping.pMappedView = MapViewOfFile(
        g_cleanSampMapping.hMapping,
        FILE_MAP_READ,
        0,
        0,
        0
    );

    if (!g_cleanSampMapping.pMappedView)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to map view of file (Error: %d)", GetLastError());
        CloseHandle(g_cleanSampMapping.hMapping);
        CloseHandle(g_cleanSampMapping.hFile);
        return false;
    }

    g_cleanSampMapping.isValid = true;
    te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Clean SAMP.dll mapped successfully (Size: 0x%X bytes)", g_cleanSampMapping.fileSize);

    return true;
}

// Cleanup clean executable mapping
void CleanupCleanMapping(CleanExecutableMapping& mapping)
{
    if (mapping.pMappedView)
    {
        UnmapViewOfFile(mapping.pMappedView);
        mapping.pMappedView = nullptr;
    }

    if (mapping.hMapping)
    {
        CloseHandle(mapping.hMapping);
        mapping.hMapping = nullptr;
    }

    if (mapping.hFile && mapping.hFile != INVALID_HANDLE_VALUE)
    {
        CloseHandle(mapping.hFile);
        mapping.hFile = INVALID_HANDLE_VALUE;
    }

    mapping.isValid = false;
}

// Convert RVA (Relative Virtual Address) to file offset
DWORD RvaToFileOffset(const CleanExecutableMapping& mapping, UINT32 rva)
{
    if (!mapping.isValid || !mapping.pMappedView)
        return 0;

    PIMAGE_DOS_HEADER pDosHeader = static_cast<PIMAGE_DOS_HEADER>(mapping.pMappedView);
    if (pDosHeader->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;

    PIMAGE_NT_HEADERS pNtHeaders = reinterpret_cast<PIMAGE_NT_HEADERS>(
        static_cast<BYTE*>(mapping.pMappedView) + pDosHeader->e_lfanew
        );

    if (pNtHeaders->Signature != IMAGE_NT_SIGNATURE)
        return 0;

    PIMAGE_SECTION_HEADER pSectionHeader = IMAGE_FIRST_SECTION(pNtHeaders);

    for (WORD i = 0; i < pNtHeaders->FileHeader.NumberOfSections; i++)
    {
        DWORD sectionStart = pSectionHeader[i].VirtualAddress;
        DWORD sectionEnd = sectionStart + pSectionHeader[i].Misc.VirtualSize;

        if (rva >= sectionStart && rva < sectionEnd)
        {
            DWORD offset = rva - sectionStart;
            return pSectionHeader[i].PointerToRawData + offset;
        }
    }

    return 0;
}

// Read bytes from clean GTA SA executable mapping
bool ReadFromCleanGta(UINT32 address, BYTE* buffer, UINT16 count)
{
    if (!g_cleanGtaMapping.isValid || !g_cleanGtaMapping.pMappedView)
        return false;

    // Convert runtime address to RVA
    if (address < GTA_BASE_START || address > GTA_BASE_END)
        return false;

    UINT32 rva = address - GTA_BASE_START;
    DWORD fileOffset = RvaToFileOffset(g_cleanGtaMapping, rva);

    if (fileOffset == 0 || fileOffset + count > g_cleanGtaMapping.fileSize)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Invalid file offset for GTA address 0x%X (RVA: 0x%X, Offset: 0x%X)",
            address, rva, fileOffset);
        return false;
    }

    BYTE* pSource = static_cast<BYTE*>(g_cleanGtaMapping.pMappedView) + fileOffset;
    memcpy(buffer, pSource, count);

    return true;
}

// Read bytes from clean SAMP.dll mapping
bool ReadFromCleanSamp(UINT32 offset, BYTE* buffer, UINT16 count)
{
    if (!g_cleanSampMapping.isValid || !g_cleanSampMapping.pMappedView)
        return false;

    // Validate offset (from decompiled code: address <= 0xC3500)
    if (offset > SAMP_MAX_OFFSET)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] SAMP offset 0x%X exceeds maximum allowed offset 0x%X",
            offset, SAMP_MAX_OFFSET);
        return false;
    }

    DWORD fileOffset = RvaToFileOffset(g_cleanSampMapping, offset);

    if (fileOffset == 0 || fileOffset + count > g_cleanSampMapping.fileSize)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Invalid file offset for SAMP offset 0x%X (File Offset: 0x%X)",
            offset, fileOffset);
        return false;
    }

    BYTE* pSource = static_cast<BYTE*>(g_cleanSampMapping.pMappedView) + fileOffset;
    memcpy(buffer, pSource, count);

    return true;
}

// Calculate checksum from clean GTA SA executable
UINT8 CalculateCleanGtaChecksum(UINT32 address, UINT16 offset, UINT16 count)
{
    UINT8 checksum = 0;
    BYTE buffer[256];

    if (count > 256)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Count too large for clean checksum: %d", count);
        return 0;
    }

    if (ReadFromCleanGta(address + offset, buffer, count))
    {
        for (UINT16 i = 0; i < count; i++)
        {
            checksum ^= (buffer[i] & 0xCC);
        }

        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Calculated clean GTA checksum: address=0x%X, offset=0x%X, count=0x%X -> checksum=%d",
            address, offset, count, checksum);

        return checksum;
    }
    else
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to read from clean GTA executable at 0x%X", address);
        return 0;
    }
}

// Calculate checksum from clean SAMP.dll
UINT8 CalculateCleanSampChecksum(UINT32 sampOffset, UINT16 offset, UINT16 count)
{
    UINT8 checksum = 0;
    BYTE buffer[256];

    if (count > 256)
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Count too large for clean SAMP checksum: %d", count);
        return 0;
    }

    if (ReadFromCleanSamp(sampOffset + offset, buffer, count))
    {
        for (UINT16 i = 0; i < count; i++)
        {
            checksum ^= (buffer[i] & 0xCC);
        }

        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Calculated clean SAMP checksum: offset=0x%X, offset=0x%X, count=0x%X -> checksum=%d",
            sampOffset, offset, count, checksum);

        return checksum;
    }
    else
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Failed to read from clean SAMP.dll at offset 0x%X", sampOffset);
        return 0;
    }
}

// Get model info pointer from model ID (similar to sub_100A7A40)
UINT32 GetModelInfoPointer(UINT32 modelId)
{
    if (modelId > GTA_MAX_MODEL_ID)
        return 0;

    UINT32 modelPointerAddress = GTA_MODEL_POOL_ARRAY + (modelId * 4);
    UINT32 modelPointer = 0;

    if (SafeReadDword(modelPointerAddress, modelPointer))
    {
        return modelPointer;
    }

    return 0;
}

// Capture bytes from a specific address and store in cache
bool CaptureMemoryAtAddress(UINT32 address, UINT16 maxBytes = 256)
{
    CapturedMemory captured;
    captured.count = maxBytes;
    captured.isValid = false;

    BYTE* pAddr = reinterpret_cast<BYTE*>(address);

    if (SafeMemCopy(captured.bytes, pAddr, maxBytes))
    {
        captured.isValid = true;

        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);

            // Check if already captured
            if (g_capturedMemoryCache.find(address) != g_capturedMemoryCache.end())
            {
                return true; // Already captured
            }

            g_capturedMemoryCache[address] = captured;
        }

        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Captured %d bytes at 0x%X: %02X %02X %02X %02X %02X %02X...",
            maxBytes, address,
            captured.bytes[0], captured.bytes[1], captured.bytes[2],
            captured.bytes[3], captured.bytes[4], captured.bytes[5]);

        return true;
    }
    else
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Exception while capturing bytes at 0x%X", address);
        return false;
    }
}

// Get captured memory from cache
CapturedMemory GetCapturedMemory(UINT32 address)
{
    std::lock_guard<std::mutex> lock(g_cacheMutex);

    auto it = g_capturedMemoryCache.find(address);
    if (it != g_capturedMemoryCache.end() && it->second.isValid)
    {
        return it->second;
    }

    CapturedMemory invalid;
    invalid.isValid = false;
    return invalid;
}

// Initialize samp.dll info
void InitSampModuleInfo()
{
    if (g_sampModule) return;

    g_sampModule = GetModuleHandleA("samp.dll");
    if (g_sampModule)
    {
        MODULEINFO modInfo;
        if (GetModuleInformation(GetCurrentProcess(), g_sampModule, &modInfo, sizeof(modInfo)))
        {
            g_sampBase = reinterpret_cast<UINT32>(modInfo.lpBaseOfDll);
            g_sampSize = modInfo.SizeOfImage;
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] samp.dll base: 0x%X, size: 0x%X", g_sampBase, g_sampSize);
        }
    }
}

// Check if address is in legitimate module range
bool IsAddressInLegitRange(UINT32 address)
{
    // GTA SA range
    if (address >= GTA_BASE_START && address <= GTA_BASE_END)
        return true;

    // samp.dll range
    if (g_sampBase && address >= g_sampBase && address < g_sampBase + g_sampSize)
        return true;

    return false;
}

// Detect if instruction is a hook (jmp/call to external module)
bool IsHookedInstruction(UINT32 address, UINT32& destAddr, char* moduleName = nullptr, size_t moduleNameSize = 0)
{
    BYTE byte0 = 0, byte1 = 0;
    INT32 offset = 0;

    if (!SafeReadByte(address, byte0))
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Exception while checking hook at 0x%X", address);
        return false;
    }

    // Check for E9 (jmp rel32)
    if (byte0 == 0xE9)
    {
        if (SafeMemCopy(&offset, reinterpret_cast<void*>(address + 1), sizeof(INT32)))
        {
            destAddr = address + 5 + offset;

            if (!IsAddressInLegitRange(destAddr))
            {
                if (moduleName && moduleNameSize > 0)
                {
                    GetModuleNameFromAddress(destAddr, moduleName, moduleNameSize);
                }
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Detected JMP hook at 0x%X -> 0x%X (outside legit range)", address, destAddr);
                return true;
            }
        }
    }
    // Check for E8 (call rel32)
    else if (byte0 == 0xE8)
    {
        if (SafeMemCopy(&offset, reinterpret_cast<void*>(address + 1), sizeof(INT32)))
        {
            destAddr = address + 5 + offset;

            if (!IsAddressInLegitRange(destAddr))
            {
                if (moduleName && moduleNameSize > 0)
                {
                    GetModuleNameFromAddress(destAddr, moduleName, moduleNameSize);
                }
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Detected CALL hook at 0x%X -> 0x%X (outside legit range)", address, destAddr);
                return true;
            }
        }
    }
    // Check for FF 25 (jmp [addr]) - indirect jump
    else if (byte0 == 0xFF)
    {
        if (SafeReadByte(address + 1, byte1) && byte1 == 0x25)
        {
            UINT32 pJmpAddrValue = 0;
            if (SafeMemCopy(&pJmpAddrValue, reinterpret_cast<void*>(address + 2), sizeof(UINT32)))
            {
                UINT32 jmpTarget = 0;
                if (SafeMemCopy(&jmpTarget, reinterpret_cast<void*>(pJmpAddrValue), sizeof(UINT32)))
                {
                    destAddr = jmpTarget;

                    if (!IsAddressInLegitRange(destAddr))
                    {
                        if (moduleName && moduleNameSize > 0)
                        {
                            GetModuleNameFromAddress(destAddr, moduleName, moduleNameSize);
                        }
                        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Detected indirect JMP hook at 0x%X -> 0x%X (outside legit range)", address, destAddr);
                        return true;
                    }
                }
            }
        }
    }

    return false;
}

// Calculate checksum like server does (XOR with 0xCC mask)
UINT8 CalculateChecksum(UINT32 address, UINT16 offset, UINT16 count)
{
    UINT8 checksum = 0;
    BYTE value = 0;

    for (UINT16 i = 0; i < count; i++)
    {
        if (SafeReadByte(address + offset + i, value))
        {
            checksum ^= (value & 0xCC);
        }
        else
        {
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Exception while calculating checksum at 0x%X+0x%X", address, offset);
            break;
        }
    }

    return checksum;
}

// Calculate checksum from cached/captured memory
UINT8 CalculateChecksumFromCache(UINT32 baseAddress, UINT16 offset, UINT16 count)
{
    UINT8 checksum = 0;

    CapturedMemory captured = GetCapturedMemory(baseAddress);

    if (captured.isValid)
    {
        // Make sure we don't read beyond captured data
        if (offset + count <= captured.count)
        {
            for (UINT16 i = 0; i < count; i++)
            {
                checksum ^= (captured.bytes[offset + i] & 0xCC);
            }

            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Calculated checksum from cache: base=0x%X, offset=0x%X, count=0x%X -> checksum=%d",
                baseAddress, offset, count, checksum);

            return checksum;
        }
    }

    // Fallback to current memory if not in cache
    return CalculateChecksum(baseAddress, offset, count);
}

bool OnIncomingRPC(const te::sdk::RpcContext& ctx)
{
    if (ctx.rpcId == 103/*ClientCheck*/)
    {
        if (!g_initialized)
        {
            InitSampModuleInfo();
            te::sdk::helper::samp::AddChatMessage("[ #TE ] SCC Anticheat Bypass by WaterSmoke Loaded !", D3DCOLOR_XRGB(0, 0xFF, 0));
            te::sdk::helper::samp::AddChatMessage("[ #TE ] Edition: Vice RP (Clean Executables)", D3DCOLOR_XRGB(0, 0xFF, 0xFF));
            g_initialized = true;
        }

        UINT8 type = 0;
        UINT32 address = 0;
        UINT16 offset = 0;
        UINT16 count = 0;

        (*static_cast<BitStream*>(ctx.bitStream)).Read(type);
        (*static_cast<BitStream*>(ctx.bitStream)).Read(address);
        (*static_cast<BitStream*>(ctx.bitStream)).Read(offset);
        (*static_cast<BitStream*>(ctx.bitStream)).Read(count);

        UINT8 response = 0;
        bool shouldRespond = false;

        // Validate offset and count ranges
        if (offset > 0x100 || count > 0x100 || count < 2)
        {
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Invalid offset/count: offset=0x%X, count=0x%X", offset, count);
            return true;
        }

        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] ClientCheck: type=0x%X, address=0x%X, offset=0x%X, count=0x%X",
            type, address, offset, count);

        UINT32 targetAddr = 0;

        if (type == 0x5)
        {
            // Type 0x5: GTA SA executable - ALWAYS read from clean executable
            targetAddr = address;

            // Check if address is hooked (for logging purposes)
            UINT32 destAddr = 0;
            char moduleName[MAX_PATH] = { 0 };
            bool isHooked = IsHookedInstruction(targetAddr, destAddr, moduleName, sizeof(moduleName));

            if (isHooked)
            {
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] HOOK DETECTED at 0x%X -> 0x%X (Module: %s)",
                    targetAddr, destAddr, moduleName[0] ? moduleName : "Unknown");

                if (IsAsiModule(moduleName))
                {
                    te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] ASI module detected (%s), using clean executable anyway", moduleName);
                }
            }

            // ALWAYS use clean executable for type 0x5
            response = CalculateCleanGtaChecksum(targetAddr, offset, count);

            if (response == 0)
            {
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] WARNING: Clean GTA checksum returned 0, falling back to current memory");
                response = CalculateChecksum(targetAddr, offset, count);
            }

            shouldRespond = true;
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Type 0x5 response from clean GTA executable: %d", response);
        }
        else if (type == 0x45)
        {
            // Type 0x45: samp.dll checks (relative to module base) - ALWAYS read from clean SAMP.dll

            // Validate offset (from decompiled code)
            if (address > SAMP_MAX_OFFSET)
            {
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Type 0x45: Invalid SAMP offset 0x%X (exceeds 0x%X)", address, SAMP_MAX_OFFSET);
                return true;
            }

            targetAddr = g_sampBase + address;

            // Check if address is hooked (for logging purposes)
            UINT32 destAddr = 0;
            char moduleName[MAX_PATH] = { 0 };
            bool isHooked = IsHookedInstruction(targetAddr, destAddr, moduleName, sizeof(moduleName));

            if (isHooked)
            {
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] HOOK DETECTED at samp.dll+0x%X (0x%X) -> 0x%X (Module: %s)",
                    address, targetAddr, destAddr, moduleName[0] ? moduleName : "Unknown");

                if (IsAsiModule(moduleName))
                {
                    te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] ASI module detected (%s), using clean SAMP.dll anyway", moduleName);
                }
            }

            // ALWAYS use clean SAMP.dll for type 0x45
            response = CalculateCleanSampChecksum(address, offset, count);

            if (response == 0)
            {
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] WARNING: Clean SAMP checksum returned 0, falling back to current memory");
                response = CalculateChecksum(targetAddr, offset, count);
            }

            shouldRespond = true;
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Type 0x45 response from clean SAMP.dll: %d", response);
        }
        else if (type == 0x46)
        {
            // Type 0x46: Model info check (address is model ID)
            UINT32 modelPointer = GetModelInfoPointer(address);

            if (modelPointer)
            {
                targetAddr = modelPointer;
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Type 0x46: Model ID %d -> pointer 0x%X",
                    address, modelPointer);

                response = CalculateChecksum(targetAddr, offset, count);
                shouldRespond = true;
            }
            else
            {
                te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Type 0x46: Model ID %d has no valid pointer, responding 0",
                    address);
                response = 0;
                shouldRespond = true;
            }
        }
        else
        {
            // Unknown type - calculate from current memory
            targetAddr = address;
            response = CalculateChecksum(targetAddr, offset, count);
            shouldRespond = true;
            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Unknown type 0x%X, responding with current memory checksum: %d", type, response);
        }

        if (shouldRespond)
        {
            BitStream bsResponse;
            bsResponse.Write(type);
            bsResponse.Write(address);
            bsResponse.Write(response);

            te::sdk::LocalClient->SendRPC(103, &bsResponse);

            te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] Sent response: type=0x%X, address=0x%X, response=%d",
                type, address, response);

            return false; // Block original RPC processing
        }
    }

    return true;
}

void Init()
{
    // Initialize clean GTA SA executable mapping FIRST
    if (!InitCleanGtaMapping())
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] CRITICAL: Failed to initialize clean GTA SA executable mapping!");
        te::sdk::helper::samp::AddChatMessage("[ #TE ] ERROR: Failed to load clean GTA SA executable!", D3DCOLOR_XRGB(0xFF, 0, 0));
    }

    // Initialize clean SAMP.dll mapping
    if (!InitCleanSampMapping())
    {
        te::sdk::helper::logging::Log("[ SCC-AC-Bypass ] CRITICAL: Failed to initialize clean SAMP.dll mapping!");
        te::sdk::helper::samp::AddChatMessage("[ #TE ] ERROR: Failed to load clean SAMP.dll!", D3DCOLOR_XRGB(0xFF, 0, 0));
    }

    while (!te::sdk::InitRakNetHooks())
    {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    te::sdk::RegisterRaknetCallback(HookType::IncomingRpc, OnIncomingRPC);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
    {
        std::thread(Init).detach();
    }
    else if (ul_reason_for_call == DLL_PROCESS_DETACH)
    {
        CleanupCleanMapping(g_cleanGtaMapping);
        CleanupCleanMapping(g_cleanSampMapping);
    }
    return TRUE;
}