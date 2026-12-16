/** @file axchd.cpp
 *  @brief Susie 64-bit archive API adapter for CHD-contained filesystems.
 */
#include "chddecode.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <string>

#define AX_EXPORT extern "C" __declspec(dllexport)
using Progress = int (__stdcall *)(int, int, LONG_PTR);
constexpr int OK=0, CANCEL=1, UNKNOWN=2, BROKEN=3, NO_MEMORY=4, MEMORY=5, READ_ERROR=6, WRITE_ERROR=9;
constexpr std::size_t PATH_MAXIMUM=200;

#pragma pack(push,1)
struct FileInfoA { unsigned char method[8]; ULONG_PTR position,compsize,filesize,timestamp; char path[PATH_MAXIMUM],filename[PATH_MAXIMUM]; unsigned long crc; char dummy[4]; };
struct FileInfoW { unsigned char method[8]; ULONG_PTR position,compsize,filesize,timestamp; wchar_t path[PATH_MAXIMUM],filename[PATH_MAXIMUM]; unsigned long crc; char dummy[4]; };
#pragma pack(pop)

namespace {
struct Cache { const std::uint8_t* memoryBase=nullptr; std::size_t memorySize=0; std::shared_ptr<axchd::Input> input; std::unique_ptr<axchd::Archive> archive; };
thread_local Cache cache;

std::wstring wide(const char* s) { if(!s)return{};int n=MultiByteToWideChar(CP_ACP,0,s,-1,nullptr,0);std::wstring r(n?std::size_t(n):0,L'\0');if(n)MultiByteToWideChar(CP_ACP,0,s,-1,r.data(),n);if(!r.empty())r.pop_back();return r; }
std::string ansi(const std::wstring& s) { int n=WideCharToMultiByte(CP_ACP,0,s.data(),int(s.size()),nullptr,0,nullptr,nullptr);std::string r(n,'\0');if(n)WideCharToMultiByte(CP_ACP,0,s.data(),int(s.size()),r.data(),n,nullptr,nullptr);return r; }
template<class C> void copyText(C* out,std::size_t cap,const std::basic_string<C>& s){if(!cap)return;auto n=std::min(cap-1,s.size());std::copy_n(s.data(),n,out);out[n]=0;}

bool fileMagic(const wchar_t* path) { if(!path)return false;HANDLE h=CreateFileW(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);if(h==INVALID_HANDLE_VALUE)return false;char b[8];DWORD n=0;bool ok=ReadFile(h,b,8,&n,nullptr)&&n==8&&axchd::hasChdSignature(b,8);CloseHandle(h);return ok; }

bool memoryMagicSafely(const void* data) {
    unsigned char header[8];
    SIZE_T bytesRead = 0;
    return ReadProcessMemory(GetCurrentProcess(), data, header, sizeof(header), &bytesRead) &&
           bytesRead == sizeof(header) && axchd::hasChdSignature(header, sizeof(header));
}

bool handleMagicSafely(void* value) {
    // Kernel handles are aligned.  runsph deliberately passes 0x7f here;
    // calling a handle API with that value can raise STATUS_INVALID_HANDLE
    // before the API has a chance to return an error.
    if ((reinterpret_cast<ULONG_PTR>(value) & 3U) != 0) return false;
    __try {
        const HANDLE handle = static_cast<HANDLE>(value);
        if (!handle || handle == INVALID_HANDLE_VALUE || GetFileType(handle) == FILE_TYPE_UNKNOWN)
            return false;

        LARGE_INTEGER original{};
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(handle, zero, &original, FILE_CURRENT)) return false;
        if (!SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN)) return false;

        unsigned char header[8]{};
        DWORD read = 0;
        const bool supported = ReadFile(handle, header, sizeof(header), &read, nullptr) &&
                               read == sizeof(header) && axchd::hasChdSignature(header, sizeof(header));
        SetFilePointerEx(handle, original, nullptr, FILE_BEGIN);
        return supported;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool isSupportedData(const void* data) {
    if (!data) return false;
    // Susie's legacy handle convention applies only to 16-bit values.
    // A valid header buffer may be located below 4 GiB on x64.
    const auto value = reinterpret_cast<ULONG_PTR>(data);
    if (value <= UINT16_MAX)
        return handleMagicSafely(const_cast<void*>(data));
    return memoryMagicSafely(data);
}

std::unique_ptr<axchd::Archive> openArchive(const void* source,LONG_PTR len,unsigned flag,std::shared_ptr<axchd::Input>& input){
    if((flag&7)==1){if(!source||len<=0)throw std::runtime_error("empty input");input=axchd::openMemoryInput(source,std::size_t(len));}
    else input=axchd::openFileInput(static_cast<const wchar_t*>(source),std::uint64_t(len));
    return std::make_unique<axchd::Archive>(input);
}
template<class Info> HLOCAL makeInfo(const std::vector<axchd::ArchiveEntry>& entries){auto h=LocalAlloc(LMEM_MOVEABLE|LMEM_ZEROINIT,(entries.size()+1)*sizeof(Info));if(!h)return nullptr;auto*p=static_cast<Info*>(LocalLock(h));if(!p){LocalFree(h);return nullptr;}for(std::size_t i=0;i<entries.size();++i){std::memcpy(p[i].method,"CHD",4);p[i].position=i+1;p[i].compsize=1;p[i].filesize=ULONG_PTR(entries[i].size);if constexpr(std::is_same_v<Info,FileInfoW>){copyText(p[i].path,PATH_MAXIMUM,entries[i].path);copyText(p[i].filename,PATH_MAXIMUM,entries[i].filename);}else{copyText(p[i].path,PATH_MAXIMUM,ansi(entries[i].path));copyText(p[i].filename,PATH_MAXIMUM,ansi(entries[i].filename));}}LocalUnlock(h);return h;}

template<class Info>
void fillInfo(Info& info, const axchd::ArchiveEntry& entry, std::size_t index) {
    std::memset(&info, 0, sizeof(info));
    std::memcpy(info.method, "CHD", 4);
    info.position = index + 1;
    info.compsize = 1;
    info.filesize = ULONG_PTR(entry.size);
    if constexpr (std::is_same_v<Info, FileInfoW>) {
        copyText(info.path, PATH_MAXIMUM, entry.path);
        copyText(info.filename, PATH_MAXIMUM, entry.filename);
    } else {
        copyText(info.path, PATH_MAXIMUM, ansi(entry.path));
        copyText(info.filename, PATH_MAXIMUM, ansi(entry.filename));
    }
}

std::wstring normalizeArchivePath(std::wstring path) {
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (!path.empty() && path.front() == L'\\') path.erase(path.begin());
    return path;
}

bool pathEquals(const std::wstring& left, const std::wstring& right, bool ignoreCase) {
    if (!ignoreCase) return left == right;
    return CompareStringOrdinal(left.c_str(), int(left.size()), right.c_str(), int(right.size()), TRUE) == CSTR_EQUAL;
}

template<class Char> int pluginInfo(int no,Char* buf,int cap){std::basic_string<Char>s;if(no==0)s={Char('0'),Char('0'),Char('A'),Char('M')};else if(no==1){if constexpr(std::is_same_v<Char,wchar_t>)s=L"CHD archive plug-in 0.2";else s="CHD archive plug-in 0.2";}else if(no==2){if constexpr(std::is_same_v<Char,wchar_t>)s=L"*.chd";else s="*.chd";}else if(no==3){if constexpr(std::is_same_v<Char,wchar_t>)s=L"CHD disk image";else s="CHD disk image";}else return 0;if(buf&&cap>0)copyText(buf,std::size_t(cap),s);return int(s.size());}

template<class Info, class Char> int getArchiveInfo(const Char* src,LONG_PTR len,unsigned flag,HLOCAL*out){
    if(!out)return MEMORY;*out=nullptr;if(!src||src==reinterpret_cast<const Char*>(-1))return BROKEN;try{std::shared_ptr<axchd::Input> input;auto archive=openArchive(src,len,flag,input);auto h=makeInfo<Info>(archive->entries());if(!h)return NO_MEMORY;if((flag&7)==1){cache.memoryBase=reinterpret_cast<const std::uint8_t*>(src);cache.memorySize=std::size_t(len);cache.input=std::move(input);cache.archive=std::move(archive);}*out=h;return OK;}catch(const std::bad_alloc&){return NO_MEMORY;}catch(...){return BROKEN;}}

template<class Info>
int getFileInfoWide(const void* src, LONG_PTR len, const wchar_t* filename,
                    unsigned flag, Info* out) {
    if (!src || src == reinterpret_cast<const void*>(-1) || !filename ||
        filename == reinterpret_cast<const wchar_t*>(-1) || !out) return BROKEN;
    try {
        std::shared_ptr<axchd::Input> input;
        auto archive = openArchive(src, len, flag, input);
        const auto requested = normalizeArchivePath(filename);
        const bool ignoreCase = (flag & 0x1000U) != 0;
        const auto& entries = archive->entries();
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto fullPath = normalizeArchivePath(entries[i].path + entries[i].filename);
            if (pathEquals(fullPath, requested, ignoreCase)) {
                fillInfo(*out, entries[i], i);
                if ((flag & 7) == 1) {
                    cache.memoryBase = reinterpret_cast<const std::uint8_t*>(src);
                    cache.memorySize = std::size_t(len);
                    cache.input = std::move(input);
                    cache.archive = std::move(archive);
                }
                return OK;
            }
        }
        return UNKNOWN;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    } catch (...) {
        return BROKEN;
    }
}

template<class Char> int getFile(const Char* src,LONG_PTR len,Char* dest,unsigned flag,Progress progress,LONG_PTR data){
    if(!src||src==reinterpret_cast<const Char*>(-1)||!dest)return BROKEN;
    try{std::unique_ptr<axchd::Archive> owned;axchd::Archive* arc=nullptr;std::size_t index=0;if((flag&7)==1){auto p=reinterpret_cast<const std::uint8_t*>(src);if(!cache.archive||!cache.memoryBase||p<=cache.memoryBase)return BROKEN;auto position=std::size_t(p-cache.memoryBase);if(position==0)return BROKEN;index=position-1;arc=cache.archive.get();}else{std::shared_ptr<axchd::Input> input;std::wstring sourcePath;if constexpr(std::is_same_v<Char,wchar_t>)sourcePath=src;else sourcePath=wide(src);input=axchd::openFileInput(sourcePath,0);owned=std::make_unique<axchd::Archive>(input);arc=owned.get();if(len<=0)return BROKEN;index=std::size_t(len-1);}if(index>=arc->entries().size())return BROKEN;if(progress&&progress(0,100,data))return CANCEL;auto bytes=arc->extract(index);if(progress&&progress(90,100,data))return CANCEL;
        if((flag&0x700)==0x100){auto ph=reinterpret_cast<HLOCAL*>(dest);if(!ph)return MEMORY;*ph=LocalAlloc(LMEM_MOVEABLE,bytes.empty()?1:bytes.size());if(!*ph)return NO_MEMORY;auto p=LocalLock(*ph);if(!p){LocalFree(*ph);*ph=nullptr;return MEMORY;}if(!bytes.empty())std::memcpy(p,bytes.data(),bytes.size());LocalUnlock(*ph);}else{if(!dest)return WRITE_ERROR;std::wstring directory;if constexpr(std::is_same_v<Char,wchar_t>)directory=dest;else directory=wide(dest);std::filesystem::path out(directory);if(!directory.empty()){std::error_code ec;std::filesystem::create_directories(out,ec);if(ec)return WRITE_ERROR;}out/=arc->entries()[index].filename;HANDLE h=CreateFileW(out.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);if(h==INVALID_HANDLE_VALUE)return WRITE_ERROR;DWORD wrote=0;bool ok=bytes.size()<=MAXDWORD&&WriteFile(h,bytes.data(),DWORD(bytes.size()),&wrote,nullptr)&&wrote==bytes.size();CloseHandle(h);if(!ok)return WRITE_ERROR;}if(progress)progress(100,100,data);return OK;
    }catch(const std::bad_alloc&){return NO_MEMORY;}catch(...){return READ_ERROR;}}
} // namespace

AX_EXPORT int __stdcall GetPluginInfo(int n,char*b,int c){return pluginInfo(n,b,c);}
AX_EXPORT int __stdcall GetPluginInfoW(int n,wchar_t*b,int c){return pluginInfo(n,b,c);}
AX_EXPORT int __stdcall IsSupported(const char* filename,void* data){if(data)return isSupportedData(data)?1:0;return fileMagic(wide(filename).c_str())?1:0;}
AX_EXPORT int __stdcall IsSupportedW(const wchar_t* filename,void* data){if(data)return isSupportedData(data)?1:0;return fileMagic(filename)?1:0;}
AX_EXPORT int __stdcall GetArchiveInfo(const char* src,LONG_PTR len,unsigned flag,HLOCAL*out){if(!src||src==reinterpret_cast<const char*>(-1))return BROKEN;if((flag&7)==0){auto w=wide(src);return getArchiveInfo<FileInfoA>(w.c_str(),len,flag,out);}return getArchiveInfo<FileInfoA>(src,len,flag,out);}
AX_EXPORT int __stdcall GetArchiveInfoW(const wchar_t* src,LONG_PTR len,unsigned flag,HLOCAL*out){return getArchiveInfo<FileInfoW>(src,len,flag,out);}
AX_EXPORT int __stdcall GetFileInfo(const char* src,LONG_PTR len,const char* filename,unsigned flag,FileInfoA*out){if(!src||src==reinterpret_cast<const char*>(-1)||!filename||filename==reinterpret_cast<const char*>(-1))return BROKEN;auto name=wide(filename);if((flag&7)==0){auto source=wide(src);return getFileInfoWide(source.c_str(),len,name.c_str(),flag,out);}return getFileInfoWide(src,len,name.c_str(),flag,out);}
AX_EXPORT int __stdcall GetFileInfoW(const wchar_t* src,LONG_PTR len,const wchar_t* filename,unsigned flag,FileInfoW*out){return getFileInfoWide(src,len,filename,flag,out);}
AX_EXPORT int __stdcall GetFile(const char*src,LONG_PTR len,char*dest,unsigned flag,Progress cb,LONG_PTR data){return getFile(src,len,dest,flag,cb,data);}
AX_EXPORT int __stdcall GetFileW(const wchar_t*src,LONG_PTR len,wchar_t*dest,unsigned flag,Progress cb,LONG_PTR data){return getFile(src,len,dest,flag,cb,data);}
