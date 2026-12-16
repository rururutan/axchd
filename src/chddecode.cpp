/** @file chddecode.cpp
 *  @brief CHD hunk access and ISO9660/FAT12/16/32 filesystem decoding.
 */
#include "chddecode.h"

#include <windows.h>
#include <libchdr/chd.h>
#include <libchdr/cdrom.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace axchd {
namespace {
std::uint64_t unixTimestamp(const SYSTEMTIME& utc, int offsetMinutes = 0) {
    FILETIME fileTime{};
    if (!SystemTimeToFileTime(&utc, &fileTime)) return 0;
    ULARGE_INTEGER ticks{};
    ticks.LowPart = fileTime.dwLowDateTime;
    ticks.HighPart = fileTime.dwHighDateTime;
    constexpr std::int64_t unixEpochSeconds = 11644473600LL;
    const auto seconds = std::int64_t(ticks.QuadPart / 10000000) -
                         unixEpochSeconds - offsetMinutes * 60;
    return seconds > 0 ? std::uint64_t(seconds) : 0;
}

std::uint64_t isoTimestamp(const std::uint8_t* date) {
    const int offset = date[6] < 128 ? date[6] : int(date[6]) - 256;
    if (offset < -48 || offset > 52) return 0;
    const SYSTEMTIME recorded{WORD(1900 + date[0]), date[1], 0, date[2],
                              date[3], date[4], date[5], 0};
    return unixTimestamp(recorded, offset * 15);
}

std::uint16_t le16(const std::uint8_t* p) { return std::uint16_t(p[0] | (p[1] << 8)); }

std::uint64_t fatTimestamp(const std::uint8_t* entry) {
    const auto time = le16(entry + 22);
    const auto date = le16(entry + 24);
    const SYSTEMTIME local{WORD(1980 + (date >> 9)), WORD((date >> 5) & 15), 0,
                           WORD(date & 31), WORD(time >> 11),
                           WORD((time >> 5) & 63), WORD((time & 31) * 2), 0};
    FILETIME validated{};
    SYSTEMTIME utc{};
    if (!SystemTimeToFileTime(&local, &validated) ||
        !TzSpecificLocalTimeToSystemTimeEx(nullptr, &local, &utc)) return 0;
    return unixTimestamp(utc);
}
std::uint32_t le32(const std::uint8_t* p) { return std::uint32_t(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24)); }

class FileInput final : public Input {
public:
    FileInput(const std::wstring& path, std::uint64_t base) : base_(base) {
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER n{};
        if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &n) || base > std::uint64_t(n.QuadPart))
            throw std::runtime_error("Cannot open CHD file");
        size_ = std::uint64_t(n.QuadPart) - base;
    }
    ~FileInput() override { if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_); }
    std::uint64_t size() const override { return size_; }
    bool read(std::uint64_t off, void* data, std::size_t count) override {
        if (off > size_ || count > size_ - off || count > MAXDWORD) return false;
        LARGE_INTEGER pos{}; pos.QuadPart = LONGLONG(base_ + off);
        DWORD got = 0;
        return SetFilePointerEx(file_, pos, nullptr, FILE_BEGIN) &&
               ReadFile(file_, data, DWORD(count), &got, nullptr) && got == count;
    }
private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    std::uint64_t base_ = 0, size_ = 0;
};

class MemoryInput final : public Input {
public:
    MemoryInput(const void* p, std::size_t n) : data_(static_cast<const std::uint8_t*>(p)), size_(n) {}
    std::uint64_t size() const override { return size_; }
    bool read(std::uint64_t off, void* out, std::size_t n) override {
        if (!data_ || off > size_ || n > size_ - std::size_t(off)) return false;
        std::memcpy(out, data_ + std::size_t(off), n); return true;
    }
private:
    const std::uint8_t* data_; std::size_t size_;
};

struct CallbackState { std::shared_ptr<Input> input; std::uint64_t position = 0; };
std::uint64_t cbSize(void* p) { return static_cast<CallbackState*>(p)->input->size(); }
std::size_t cbRead(void* out, std::size_t size, std::size_t count, void* p) {
    auto& s = *static_cast<CallbackState*>(p);
    if (size && count > std::numeric_limits<std::size_t>::max() / size) return 0;
    const auto bytes = size * count;
    if (!s.input->read(s.position, out, bytes)) return 0;
    s.position += bytes; return count;
}
int cbClose(void*) { return 0; }
int cbSeek(void* p, std::int64_t off, int origin) {
    auto& s = *static_cast<CallbackState*>(p); std::int64_t base = 0;
    if (origin == SEEK_CUR) base = std::int64_t(s.position);
    else if (origin == SEEK_END) base = std::int64_t(s.input->size());
    else if (origin != SEEK_SET) return -1;
    if (off < -base || std::uint64_t(base + off) > s.input->size()) return -1;
    s.position = std::uint64_t(base + off); return 0;
}
const core_file_callbacks callbacks{cbSize, cbRead, cbClose, cbSeek};

std::wstring decodeIsoName(const std::uint8_t* p, std::size_t n) {
    std::string s(reinterpret_cast<const char*>(p), n);
    const auto semi = s.find(';'); if (semi != std::string::npos) s.resize(semi);
    int count = MultiByteToWideChar(CP_ACP, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(count, L'\0'); if (count) MultiByteToWideChar(CP_ACP, 0, s.data(), int(s.size()), out.data(), count);
    return out;
}
} // namespace

struct Archive::Impl {
    std::shared_ptr<Input> input; CallbackState state; chd_file* chd = nullptr; const chd_header* header = nullptr;
    std::vector<std::uint8_t> hunk; std::uint32_t cached = UINT32_MAX;
    std::vector<ArchiveEntry> files; int isoOffset = -1;
    struct Track {
        std::uint64_t start, lba;
        std::uint32_t frames, pregap, payload;
        bool audio, littleEndian;
        int isoOffset = -1;
        std::uint64_t isoBase = 0;
    };
    std::vector<Track> tracks;
    int currentTrack = -1;
    std::uint32_t part=0, fatStart=0, dataStart=0, rootStart=0; int bps=512, spc=1, fatBits=0;

    explicit Impl(std::shared_ptr<Input> in) : input(std::move(in)), state{input, 0} {
        const auto e = chd_open_core_file_callbacks(&callbacks, &state, CHD_OPEN_READ, nullptr, &chd);
        if (e != CHDERR_NONE) throw std::runtime_error(chd_error_string(e));
        try {
            header = chd_get_header(chd);
            if (!header || !header->hunkbytes || !header->unitbytes)
                throw std::runtime_error("Invalid CHD header");
            hunk.resize(header->hunkbytes);
            if (header->unitbytes < 2048) parseFat();
            else if (!parseTracks()) parseIso();
        } catch (...) {
            chd_close(chd);
            throw;
        }
    }
    ~Impl() { if (chd) chd_close(chd); }
    std::vector<std::uint8_t> unit(std::uint64_t index) {
        const auto off=index*header->unitbytes; auto hn=std::uint32_t(off/header->hunkbytes); auto within=std::uint32_t(off%header->hunkbytes);
        if (hn != cached) { auto e=chd_read(chd,hn,hunk.data()); if(e!=CHDERR_NONE) throw std::runtime_error(chd_error_string(e)); cached=hn; }
        if (within + header->unitbytes > hunk.size()) throw std::runtime_error("CHD unit crosses a hunk");
        return {hunk.begin()+within,hunk.begin()+within+header->unitbytes};
    }
    std::vector<std::uint8_t> isoSector(std::uint32_t n) {
        std::uint64_t frame = n;
        int offset = isoOffset;
        if (currentTrack >= 0) {
            const auto& track = tracks[currentTrack];
            if (frame < track.isoBase || frame - track.isoBase >= track.frames - track.pregap)
                throw std::runtime_error("ISO sector outside track");
            frame = track.start + track.pregap + frame - track.isoBase;
            offset = track.isoOffset;
        }
        auto u = unit(frame);
        if (offset < 0 || std::size_t(offset + 2048) > u.size())
            throw std::runtime_error("Invalid CD sector");
        return {u.begin()+offset,u.begin()+offset+2048};
    }
    void isoDirectory(std::uint32_t sec,std::uint32_t len,const std::wstring& path,std::set<std::uint32_t>& seen) {
        if (seen.size() >= 64 || !seen.insert(sec).second) return;
        const std::uint64_t count = (std::uint64_t(len) + 2047) / 2048;
        if (std::uint64_t(sec) + count > UINT32_MAX)
            throw std::runtime_error("Invalid ISO directory extent");
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto data = isoSector(sec + std::uint32_t(i));
            const auto limit = std::min<std::uint64_t>(2048, len - i*2048);
            for (std::size_t p = 0; p + 34 <= limit;) {
                const auto* record = data.data()+p;
                const auto size = record[0];
                if (!size) break;
                const auto nameLength = record[32];
                if (size < 34 || p+size > limit || 33+nameLength > size)
                    throw std::runtime_error("Invalid ISO directory record");
                if (nameLength && !(nameLength == 1 && record[33] <= 1)) {
                    const auto name = decodeIsoName(record+33, nameLength);
                    const auto location = le32(record+2);
                    const auto bytes = le32(record+10);
                    if (record[25] & 2) isoDirectory(location, bytes, path+name+L"\\", seen);
                    else files.push_back({path, name, bytes, location, -1, false,
                                          isoTimestamp(record + 18)});
                }
                p += size;
            }
        }
        seen.erase(sec);
    }
    void parseIso() {
        auto raw=unit(16);const char sig[]="CD001";auto end=raw.begin()+std::min<std::size_t>(64,raw.size());auto it=std::search(raw.begin(),end,sig,sig+5);
        if(it==end||it==raw.begin())throw std::runtime_error("No ISO9660 filesystem");isoOffset=int(it-raw.begin())-1;
        auto pvd=isoSector(16);auto root=le32(&pvd[158]);auto len=le32(&pvd[166]);if(!root||!len)throw std::runtime_error("Invalid ISO9660 root");std::set<std::uint32_t>s;isoDirectory(root,len,L"",s);
    }
    bool parseTracks() {
        if (header->unitbytes != CD_FRAME_SIZE) return false;
        std::uint64_t start = 0, lba = 0;
        bool gdrom = false;
        for (std::uint32_t i = 0; i < 99; ++i) {
            char metadata[256]{}, type[32]{}, sub[32]{}, pgtype[32]{}, pgsub[32]{};
            std::uint32_t tag = GDROM_TRACK_METADATA_TAG;
            auto read = [&](std::uint32_t candidate) {
                tag = candidate;
                return chd_get_metadata(chd, tag, i, metadata, sizeof(metadata)-1,
                                        nullptr, nullptr, nullptr) == CHDERR_NONE;
            };
            if (!read(GDROM_TRACK_METADATA_TAG) && !read(GDROM_OLD_METADATA_TAG) &&
                !read(CDROM_TRACK_METADATA2_TAG) && !read(CDROM_TRACK_METADATA_TAG)) break;
            const bool gd = tag == GDROM_TRACK_METADATA_TAG || tag == GDROM_OLD_METADATA_TAG;
            gdrom |= gd;
            int number = 0, frames = 0, pad = 0, pregap = 0, postgap = 0;
            int fields;
            if (gd)
                fields = std::sscanf(metadata, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PAD:%d PREGAP:%d PGTYPE:%31s PGSUB:%31s POSTGAP:%d",
                                     &number, type, sub, &frames, &pad, &pregap, pgtype, pgsub, &postgap);
            else
                fields = std::sscanf(metadata, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PREGAP:%d PGTYPE:%31s PGSUB:%31s POSTGAP:%d",
                                     &number, type, sub, &frames, &pregap, pgtype, pgsub, &postgap);
            const int expected = gd ? 9 : tag == CDROM_TRACK_METADATA2_TAG ? 8 : 4;
            const int storedGap = pgtype[0] == 'V' ? pregap : 0;
            if (fields != expected || number != int(i+1) || frames <= 0 || pad < 0 ||
                pregap < 0 || postgap < 0 || std::uint64_t(pad) + storedGap >= std::uint64_t(frames) ||
                start + frames > header->logicalbytes / header->unitbytes)
                throw std::runtime_error("Invalid optical track metadata");
            const std::string mode(type);
            const bool audio = mode == "AUDIO";
            std::uint32_t payload = 2352;
            if (mode == "MODE1" || mode == "MODE2_FORM1") payload = 2048;
            else if (mode == "MODE2" || mode == "MODE2_FORM_MIX") payload = 2336;
            else if (mode == "MODE2_FORM2") payload = 2324;
            else if (!audio && mode != "MODE1_RAW" && mode != "MODE2_RAW")
                throw std::runtime_error("Unknown optical track type");
            lba += pregap;
            tracks.push_back({start, lba, std::uint32_t(frames-pad), std::uint32_t(storedGap),
                              payload, audio, tag == GDROM_OLD_METADATA_TAG});
            start += (std::uint64_t(frames) + CD_TRACK_PADDING-1) / CD_TRACK_PADDING * CD_TRACK_PADDING;
            lba += std::uint64_t(frames-storedGap) + postgap;
        }
        if (tracks.empty()) return false;
        const bool exposeTracks = gdrom || tracks.size() > 1;
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            auto& track = tracks[i];
            const auto label = (i < 9 ? L"Track0" : L"Track") + std::to_wstring(i+1);
            currentTrack = int(i);
            if (!track.audio && track.frames - track.pregap > 16) {
                auto raw = unit(track.start + track.pregap + 16);
                for (int offset : {0, 16, 24}) {
                    if (raw[offset] != 1 || std::memcmp(raw.data()+offset+1, "CD001", 5)) continue;
                    track.isoOffset = offset;
                    auto root = le32(raw.data()+offset+158);
                    auto length = le32(raw.data()+offset+166);
                    const auto first = files.size();
                    for (auto base : {track.lba, std::uint64_t(0)}) {
                        track.isoBase = base;
                        if (root < base || root-base >= track.frames-track.pregap || !length) continue;
                        try {
                            auto sector = isoSector(root);
                            if (sector[0] < 34 || sector[32] != 1 || sector[33] != 0 ||
                                le32(sector.data()+2) != root) continue;
                            std::set<std::uint32_t> seen;
                            isoDirectory(root, length, exposeTracks ? label + L"\\" : L"", seen);
                            for (auto j = first; j < files.size(); ++j) files[j].opticalTrack = currentTrack;
                            break;
                        } catch (const std::runtime_error&) {
                            files.resize(first);
                        }
                    }
                    break;
                }
            }
            if (exposeTracks || files.empty()) {
                const auto size = std::uint64_t(track.frames-track.pregap) * track.payload;
                files.push_back({L"", label + (track.audio ? L".wav" : L".bin"),
                                 size + (track.audio ? 44 : 0), 0, currentTrack, true});
            }
        }
        currentTrack = -1;
        return true;
    }

    std::vector<std::uint8_t> extractTrack(const ArchiveEntry& entry) {
        const auto& track = tracks[entry.opticalTrack];
        std::vector<std::uint8_t> out;
        if (track.audio && entry.size - 8 > UINT32_MAX)
            throw std::runtime_error("Track exceeds the RIFF size limit");
        out.reserve(std::size_t(entry.size));
        if (track.audio) {
            const auto writeTag = [&](const char* tag) { out.insert(out.end(), tag, tag+4); };
            const auto writeLE = [&](std::uint32_t value, int count) {
                for (int i = 0; i < count; ++i) out.push_back(std::uint8_t(value >> (8*i)));
            };
            writeTag("RIFF"); writeLE(std::uint32_t(entry.size-8), 4); writeTag("WAVE");
            writeTag("fmt "); writeLE(16, 4); writeLE(1, 2); writeLE(2, 2);
            writeLE(44100, 4); writeLE(176400, 4); writeLE(4, 2); writeLE(16, 2);
            writeTag("data"); writeLE(std::uint32_t(entry.size-44), 4);
        }
        for (auto frame = track.pregap; frame < track.frames; ++frame) {
            auto data = unit(track.start + frame);
            if (track.audio && !track.littleEndian)
                for (std::size_t b = 0; b < track.payload; b += 2) std::swap(data[b], data[b+1]);
            out.insert(out.end(), data.begin(), data.begin() + track.payload);
        }
        return out;
    }
    std::vector<std::uint8_t> sectors(std::uint32_t s,int n){std::vector<std::uint8_t>r(std::size_t(n)*bps);for(int i=0;i<n;i++){auto b=unit(s+i);if(b.size()<std::size_t(bps))throw std::runtime_error("Short disk sector");std::copy_n(b.begin(),bps,r.begin()+std::size_t(i)*bps);}return r;}
    std::uint32_t clusterSector(std::uint32_t c)const{return dataStart+(c-2)*spc;}
    std::uint32_t nextCluster(std::uint32_t c){auto o=fatBits==12?c+c/2:fatBits==16?c*2:c*4;auto b=unit(fatStart+o/bps);auto p=o%bps;if(p+1>=b.size())throw std::runtime_error("Invalid FAT");if(fatBits==12){auto v=b[p]|b[p+1]<<8;return(c&1)?v>>4:v&0xfff;}if(fatBits==16)return le16(&b[p]);return le32(&b[p])&0x0fffffff;}
    bool eoc(std::uint32_t c)const{return fatBits==12?c>=0xff8:fatBits==16?c>=0xfff8:c>=0x0ffffff8;}
    std::vector<std::uint8_t> chain(std::uint32_t c){std::vector<std::uint8_t>r;std::set<std::uint32_t>seen;while(c>=2&&!eoc(c)&&seen.insert(c).second){auto b=sectors(clusterSector(c),spc);r.insert(r.end(),b.begin(),b.end());c=nextCluster(c);}return r;}
    static std::wstring shortName(const std::uint8_t*p){std::string n((char*)p,8),x((char*)p+8,3);while(!n.empty()&&n.back()==' ')n.pop_back();while(!x.empty()&&x.back()==' ')x.pop_back();return decodeIsoName((const std::uint8_t*)(x.empty()?n:n+"."+x).data(),x.empty()?n.size():n.size()+1+x.size());}
    static std::wstring lfn(const std::uint8_t*p){std::wstring r;for(int x:{1,3,5,7,9,14,16,18,20,22,24,28,30}){auto c=le16(p+x);if(c&&c!=0xffff)r.push_back(wchar_t(c));}return r;}
void fatDirectory(const std::vector<std::uint8_t>&d,const std::wstring&path,std::set<std::uint32_t>&anc){std::vector<std::wstring>longs;for(std::size_t p=0;p+32<=d.size();p+=32){if(!d[p])break;if(d[p]==0xe5){longs.clear();continue;}auto a=d[p+11];if(a==0x0f){longs.insert(longs.begin(),lfn(&d[p]));continue;}if(a&8){longs.clear();continue;}std::wstring name;if(longs.empty())name=shortName(&d[p]);else for(auto&q:longs)name+=q;longs.clear();if(name==L"."||name==L".."||name.empty())continue;auto c=(std::uint32_t(le16(&d[p+20]))<<16)|le16(&d[p+26]);auto bytes=le32(&d[p+28]);if(a&0x10){if(c>=2&&anc.insert(c).second){fatDirectory(chain(c),path+name+L"\\",anc);anc.erase(c);}}else files.push_back({path,name,bytes,c,-1,false,fatTimestamp(d.data()+p)});}}
    static bool fatBoot(const std::vector<std::uint8_t>&b){if(b.size()<512||b[510]!=0x55||b[511]!=0xaa||(b[0]!=0xeb&&b[0]!=0xe9))return false;auto s=le16(&b[11]);auto c=b[13];return(s==512||s==1024||s==2048||s==4096)&&c&&!(c&(c-1))&&le16(&b[14])&&(b[16]==1||b[16]==2);}
    void parseFat(){auto b=unit(0);if(b.size()>=512&&b[510]==0x55&&b[511]==0xaa&&!fatBoot(b)){bool found=false;for(int i=0;i<4;i++){auto*p=&b[446+i*16];if(p[4]){part=le32(p+8);b=unit(part);if(fatBoot(b)){found=true;break;}}}if(!found)throw std::runtime_error("No FAT partition");}else if(!fatBoot(b))throw std::runtime_error("No FAT filesystem");bps=le16(&b[11]);spc=b[13];auto reserved=le16(&b[14]);auto fats=b[16];auto roots=le16(&b[17]);std::uint32_t total=le16(&b[19]);if(!total)total=le32(&b[32]);std::uint32_t fatSecs=le16(&b[22]);if(!fatSecs)fatSecs=le32(&b[36]);auto rootSecs=(roots*32+bps-1)/bps;fatStart=part+reserved;rootStart=fatStart+fats*fatSecs;dataStart=rootStart+rootSecs;auto clusters=(total-reserved-fats*fatSecs-rootSecs)/spc;fatBits=clusters<4085?12:clusters<65525?16:32;std::set<std::uint32_t>a;if(fatBits==32)fatDirectory(chain(le32(&b[44])),L"",a);else fatDirectory(sectors(rootStart,rootSecs),L"",a);}
    std::vector<std::uint8_t> extract(std::size_t i) {
        const auto& entry = files.at(i);
        if (entry.wholeTrack) return extractTrack(entry);
        currentTrack = entry.opticalTrack;
        std::vector<std::uint8_t> out;
        if (currentTrack >= 0 || isoOffset >= 0) {
            auto left = entry.size;
            auto sector = entry.location;
            out.reserve(std::size_t(left));
            while (left) {
                auto data = isoSector(sector++);
                auto count = std::size_t(std::min<std::uint64_t>(left, data.size()));
                out.insert(out.end(), data.begin(), data.begin()+count);
                left -= count;
            }
        } else {
            out = chain(entry.location);
            if (out.size() > entry.size) out.resize(std::size_t(entry.size));
        }
        return out;
    }
};

std::shared_ptr<Input> openFileInput(const std::wstring& p,std::uint64_t o){return std::make_shared<FileInput>(p,o);}
std::shared_ptr<Input> openMemoryInput(const void* p,std::size_t n){return std::make_shared<MemoryInput>(p,n);}
Archive::Archive(std::shared_ptr<Input> in):impl_(std::make_unique<Impl>(std::move(in))){}
Archive::~Archive()=default;Archive::Archive(Archive&&)noexcept=default;Archive&Archive::operator=(Archive&&)noexcept=default;
const std::vector<ArchiveEntry>&Archive::entries()const{return impl_->files;}
std::vector<std::uint8_t>Archive::extract(std::size_t i){return impl_->extract(i);}
bool hasChdSignature(const void* p,std::size_t n){static const char magic[]="MComprHD";return p&&n>=8&&!std::memcmp(p,magic,8);}
} // namespace axchd
