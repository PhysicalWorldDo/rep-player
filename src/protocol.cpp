#include <cstring>
#include <stdexcept>
#include "protocol.hpp"
#include "retained_cache.hpp"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <chrono>
#include <windows.h>
#include <zlib.h>
#include "migration_table.hpp"

namespace rep {
static void checkCancelled(const std::function<bool()>& cancelled){
    if(cancelled&&cancelled())throw Error("REP loading cancelled");
}
static unsigned resourceCodePage(const ReplayOptions& options,const Header& header){
    return options.resourceCodePage.value_or(header.country==4?936:dnfProfile(options.profile)?CP_ACP:949);
}
struct ReplayData {
    Bytes compressedTimeline;
    int version=10;
    uint32_t versionBits=0;
    ReplayOptions options;
    Header header;
    std::unordered_map<uint32_t,Command> dictionary;
    std::vector<std::string> rawResources,resources;
    std::vector<Bytes> resourceBytes;
    std::vector<const Command*> dense;
    uint64_t migrations=0;
    bool hasCompatibilityIgnored=false;
    ReplayData(const std::filesystem::path& path,ReplayOptions requestedOptions,const std::function<bool()>& cancelled);
};
std::span<const uint8_t> Reader::take(size_t n) {
    if(n>remaining()) throw Error("truncated structure at byte "+std::to_string(pos));
    auto s=data_.subspan(pos,n); pos+=n; return s;
}
uint32_t crc(std::span<const uint8_t> d) { return uint32_t(crc32(0,d.data(),uInt(d.size()))); }
Bytes readFile(const std::filesystem::path& p,const std::function<bool()>& cancelled) {
    checkCancelled(cancelled);
    std::ifstream f(p,std::ios::binary|std::ios::ate);
    if(!f) throw Error("cannot open "+utf8(p.wstring()));
    auto n=f.tellg(); if(n<0) throw Error("cannot obtain file length");
    Bytes b(static_cast<size_t>(n)); f.seekg(0);
    for(size_t position=0;position<b.size();){
        checkCancelled(cancelled);auto length=std::min<size_t>(1048576,b.size()-position);
        f.read(reinterpret_cast<char*>(b.data()+position),length);
        if(!f) throw Error("truncated file read");position+=length;
    }
    checkCancelled(cancelled);return b;
}
std::string utf8(std::wstring_view t) {
    if(t.empty()) return {};
    int n=WideCharToMultiByte(CP_UTF8,0,t.data(),int(t.size()),nullptr,0,nullptr,nullptr);
    std::string s(n,'\0'); WideCharToMultiByte(CP_UTF8,0,t.data(),int(t.size()),s.data(),n,nullptr,nullptr); return s;
}
std::wstring wide(std::string_view t,unsigned cp) {
    if(t.empty()) return {};
    int n=MultiByteToWideChar(cp,MB_ERR_INVALID_CHARS,t.data(),int(t.size()),nullptr,0);
    if(!n) throw Error("invalid resource string encoding");
    std::wstring s(n,L'\0'); MultiByteToWideChar(cp,MB_ERR_INVALID_CHARS,t.data(),int(t.size()),s.data(),n); return s;
}
std::string canonical(std::string s) {
    for(auto& c:s) { if(c=='\\') c='/'; else if(c>='A'&&c<='Z') c+=32; } return s;
}
std::string fileIdentityKey(const std::filesystem::path& path) {
    struct File {HANDLE handle=INVALID_HANDLE_VALUE;~File(){if(handle!=INVALID_HANDLE_VALUE)CloseHandle(handle);}} file;
    file.handle=CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    if(file.handle==INVALID_HANDLE_VALUE)throw Error("cannot identify "+utf8(path.wstring()));
    BY_HANDLE_FILE_INFORMATION info{};if(!GetFileInformationByHandle(file.handle,&info))throw Error("cannot obtain file identity");
    auto length=GetFinalPathNameByHandleW(file.handle,nullptr,0,FILE_NAME_NORMALIZED|VOLUME_NAME_DOS);
    if(!length)throw Error("cannot canonicalize file path");std::wstring resolved(length,L'\0');
    auto written=GetFinalPathNameByHandleW(file.handle,resolved.data(),length,FILE_NAME_NORMALIZED|VOLUME_NAME_DOS);
    if(!written||written>=length)throw Error("cannot canonicalize file path");resolved.resize(written);
    std::wstring lower(resolved.size(),L'\0');
    if(!LCMapStringEx(LOCALE_NAME_INVARIANT,LCMAP_LOWERCASE,resolved.data(),int(resolved.size()),lower.data(),int(lower.size()),nullptr,nullptr,0))lower=resolved;
    auto name=utf8(lower);auto words=[&](DWORD high,DWORD low){return std::to_string((uint64_t(high)<<32)|low);};
    return std::to_string(name.size())+":"+name+":"+std::to_string(info.dwVolumeSerialNumber)+":"+words(info.nFileIndexHigh,info.nFileIndexLow)+":"+words(info.nFileSizeHigh,info.nFileSizeLow)+":"+words(info.ftLastWriteTime.dwHighDateTime,info.ftLastWriteTime.dwLowDateTime)+":"+words(info.ftCreationTime.dwHighDateTime,info.ftCreationTime.dwLowDateTime);
}
const char* profileName(ProtocolProfile profile) {
    if(profile==ProtocolProfile::DnfCompatible)return "dnf-compatible";
    return dnfProfile(profile)?"dnf-july":"dfo";
}
unsigned Replay::effectiveCodePage() const {
    return resourceCodePage(options,header);
}
static std::string hexBytes(std::span<const uint8_t> bytes) {
    constexpr char digits[]="0123456789abcdef";std::string out;out.reserve(bytes.size()*2);
    for(auto byte:bytes){out.push_back(digits[byte>>4]);out.push_back(digits[byte&15]);}return out;
}
class Timeline {
    z_stream z_{};
    std::array<uint8_t,131072> buffer_{};
    size_t begin_=0,end_=0;
    bool ended_=false;
public:
    uint32_t checksum=0;
    explicit Timeline(std::span<const uint8_t> in) {
        if(in.size()>UINT_MAX) throw Error("compressed stream exceeds zlib input bound");
        z_.next_in=const_cast<Bytef*>(in.data()); z_.avail_in=uInt(in.size());
        if(inflateInit(&z_)!=Z_OK) throw Error("inflate initialization failed");
    }
    ~Timeline() { inflateEnd(&z_); }
    bool available() {
        if(begin_<end_) return true;
        if(ended_) return false;
        z_.next_out=buffer_.data(); z_.avail_out=uInt(buffer_.size());
        int r=inflate(&z_,Z_NO_FLUSH); begin_=0; end_=buffer_.size()-z_.avail_out;
        if(r==Z_STREAM_END) { ended_=true; if(z_.avail_in) throw Error("trailing bytes after zlib stream"); }
        else if(r!=Z_OK) throw Error("invalid or truncated zlib stream");
        if(!end_&&!ended_) throw Error("zlib stream makes no progress");
        return begin_<end_;
    }
    void read(void* out,size_t n) {
        auto dest=static_cast<uint8_t*>(out);
        while(n) {
            if(!available()) throw Error("truncated timeline record");
            auto k=std::min(n,end_-begin_);
            std::memcpy(dest,buffer_.data()+begin_,k);
            checksum=uint32_t(crc32(checksum,buffer_.data()+begin_,uInt(k)));
            begin_+=k; dest+=k; n-=k;
        }
    }
    template<class T> T get() { T v; read(&v,sizeof(v)); return v; }
};
Bytes inflateAll(std::span<const uint8_t> in,const std::function<bool()>& cancelled) {
    Bytes out;
    z_stream z{}; z.next_in=const_cast<Bytef*>(in.data()); z.avail_in=uInt(in.size());
    if(inflateInit(&z)!=Z_OK) throw Error("inflate initialization failed");
    struct Guard {z_stream* z; ~Guard(){inflateEnd(z);}} guard{&z};
    std::array<uint8_t,131072> b{};
    int r;
    do {
        checkCancelled(cancelled);
        z.next_out=b.data(); z.avail_out=b.size(); r=inflate(&z,Z_NO_FLUSH);
        if(r!=Z_OK&&r!=Z_STREAM_END) throw Error("invalid dictionary zlib stream");
        out.insert(out.end(),b.begin(),b.begin()+b.size()-z.avail_out);
    } while(r!=Z_STREAM_END);
    if(z.avail_in) throw Error("trailing dictionary zlib bytes"); return out;
}
bool Effect::programNull() const {
    if(!present||obsolete) return false;
    switch(type) {case 8:case 9:case 18:case 19:case 22:case 43:case 45:case 62:case 63:return true;}
    return type>66;
}
std::array<uint8_t,64> drawDefaults() {
    std::array<uint8_t,64> a{};
    put(a,8,0xffffffffu); put(a,20,1.f); put(a,24,1.f);
    put(a,28,0x4f800000u); put(a,32,0x4f800000u); put(a,52,1.f); put(a,56,1.f); return a;
}
static Bytes padded(Reader& r,uint32_t size,Bytes defaults) {
    if(size>defaults.size()) throw Error("native payload exceeds ABI size");
    auto b=r.take(size); std::copy(b.begin(),b.end(),defaults.begin()); return defaults;
}
Command decodeCommand(Bytes raw,int v,int minor,ProtocolProfile profile) {
    Command c; c.raw=std::move(raw); Reader r(c.raw);
    while(r.remaining()) {
        auto opcodeOffset=r.pos;
        if(r.remaining()<4)throw Error("truncated opcode at byte "+std::to_string(opcodeOffset));
        Instruction i; i.opcode=r.get<uint32_t>(); i.offset=uint32_t(r.pos);
        auto op=i.opcode;
        // The DNF reader and writer both transfer one byte for op66.
        // Its rendering effect is unknown. Only tolerate the standalone zero
        // record observed in minor 6, keeping the compatibility warning.
        const bool compatibility66=profile==ProtocolProfile::DnfCompatible&&(v==18||v==19)&&minor==6
            &&opcodeOffset==0&&c.raw.size()==5&&op==66&&c.raw[4]==0;
        if(op>64&&!compatibility66) throw Error("unsupported opcode "+std::to_string(op)+" at byte "+std::to_string(opcodeOffset));
        try {
        switch(op) {
        case 0: {auto t=r.get<uint32_t>(); r.take(4); if((t&255)==7) r.take(8); break;}
        case 1:case 8:case 9:case 11:case 12:case 17:case 20:
        case 31:case 34:case 35:case 36:case 37:case 41:
        case 49:case 54:case 59:case 62:break;
        case 22: {
            if(dnfProfile(profile)){auto b=r.take(4);i.native.assign(b.begin(),b.end());}break;
        }
        case 25: {
            if(dnfProfile(profile)){auto b=r.take(8);i.native.assign(b.begin(),b.end());i.resource=at<uint32_t>(b,0);}break;
        }
        case 38:case 39:case 40:i.nativeContextState=dnfProfile(profile);break;
        case 2:r.take(8);break;
        case 3:case 4: {
            i.storedSize=r.get<uint32_t>(); if(i.storedSize>64) throw Error("draw payload exceeds ABI");
            i.params=drawDefaults(); auto b=r.take(i.storedSize); std::copy(b.begin(),b.end(),i.params.begin());
            i.hasParams=true; i.auxBytes=4; i.resource=at<uint32_t>(i.params,0); i.frame=at<int16_t>(i.params,4);break;
        }
        case 5: {
            if(v<15||minor<5) {auto b=r.take(16); i.native.assign(b.begin(),b.end()); i.resource=at<uint32_t>(b,12);}
            else {i.storedSize=r.get<uint32_t>(); Bytes d(20); d[6]=1; put(d,8,0xffffffffu); put(d,12,0xffffffffu);
                i.native=padded(r,i.storedSize,std::move(d)); i.resource=at<uint32_t>(i.native,0);}
            i.auxBytes=4;break;
        }
        case 6: {
            i.storedSize=r.get<uint32_t>();
            if(i.storedSize>36)throw Error("audio payload exceeds ABI");
            Bytes defaults(36);put(defaults,28,-1);put(defaults,32,-1);
            i.native=padded(r,i.storedSize,std::move(defaults));
            i.resource=at<uint32_t>(i.native,0);break;
        }
        case 7: {i.storedSize=20;auto b=r.take(20);i.native.assign(b.begin(),b.end());break;}
        case 10: {
            auto count=r.get<uint32_t>(); auto p=r.take(64); std::copy(p.begin(),p.end(),i.params.begin()); i.hasParams=true;
            i.resource=at<uint32_t>(i.params,0); i.auxBytes=4;
            if(count>r.remaining()/10) throw Error("truncated repeated draw");
            while(count--) {int32_t length=int32_t(r.get<uint32_t>()); int32_t f=r.get<int16_t>(),x=r.get<int16_t>(),y=r.get<int16_t>(); i.instances.push_back({length,f,x,y});}break;
        }
        case 13:r.take(64);break;
        case 14:r.take(36);break;
        case 15:if(r.get<uint8_t>()) {auto b=r.take(36);i.resource=at<uint32_t>(b,0);i.frame=at<int32_t>(b,4);}break;
        case 16:r.take(1);break;
        case 18:r.take(6);break;
        case 19: {
            auto& e=i.effect; e.present=r.get<uint8_t>()!=0;
            if(v<13) {auto b=r.take(120);e.type=at<uint32_t>(b,0);e.obsolete=true;}
            else if(e.present) {
                auto t=r.get<uint32_t>(),nf=r.get<uint32_t>(); e.type=t; uint32_t nb=0,x=0,y=0;
                if(v==13) {auto res=r.get<uint32_t>(); nb=r.get<uint32_t>(); x=r.get<uint32_t>();y=r.get<uint32_t>(); if(r.get<uint32_t>()&255)e.resource=res;}
                else if(minor) {bool has=r.get<uint8_t>()!=0;auto res=r.get<uint32_t>();nb=r.get<uint32_t>();if(has)e.resource=res;}
                else {auto has=r.get<uint32_t>();auto res=r.get<uint32_t>();if(has&255)e.resource=res;}
                if(nf>r.remaining()/4) throw Error("truncated shader float vector");
                while(nf--) e.floats.push_back(r.get<float>());
                if(nb>r.remaining()/4) throw Error("truncated shader bit vector");
                while(nb--) {auto bits=r.get<uint32_t>(); if(v==13){float f;std::memcpy(&f,&bits,4);e.floats.push_back(f);}else e.bits.push_back(bits);}
                if(v==13){e.floats.push_back(float(x));e.floats.push_back(float(y));} i.resource=e.resource;
            }break;
        }
        case 21: {
            r.take(v<16&&minor!=6?76:80);
            // The current writer stores 68 bytes. Older DNF cache draws also
            // occur as a complete neutral blend push, 64-byte draw, blend pop.
            // Reading the pop into the draw leaves the blend stack unbalanced.
            const bool wrapped=profile==ProtocolProfile::DnfCompatible
                &&((v==15&&minor==5)||(v==16&&minor==6))
                &&opcodeOffset==12&&at<uint64_t>(c.raw,0)==0&&at<uint32_t>(c.raw,8)==0
                &&r.remaining()==68&&at<uint32_t>(c.raw,r.pos+64)==1;
            i.storedSize=wrapped?64:68;
            auto b=r.take(i.storedSize);
            std::copy_n(b.begin(),i.params.size(),i.params.begin());
            i.hasParams=true;i.auxBytes=4;break;
        }
        case 23: {
            // Some DNF 1.5/1.6 movie records end after the clip rectangle.
            // Limit this variant to an entire dictionary record. Keep the
            // full layout for embedded commands and records with a layer.
            const bool legacy=profile==ProtocolProfile::DnfCompatible&&(v==15||v==16)
                &&opcodeOffset==0&&r.remaining()==48;
            auto b=r.take(legacy?48:56);
            i.resource=at<uint32_t>(b,0);
            if(!legacy)i.layer=at<uint32_t>(b,48);
            break;
        }
        case 24:r.take(16);break;
        case 26:case 27:case 29:case 63:r.take(1);break;
        case 28:r.take(3);break;
        case 30: {Bytes d(32);put(d,12,1u);put(d,16,2u);i.storedSize=r.get<uint32_t>();i.native=padded(r,i.storedSize,std::move(d));break;}
        case 32: {r.take(4);r.take(size_t(r.get<uint8_t>())*2);r.take(size_t(r.get<uint8_t>())*2);i.resource=r.get<uint32_t>();i.frame=r.get<int32_t>();break;}
        case 33:i.resource=r.get<uint32_t>();i.frame=r.get<int32_t>();break;
        case 42:case 43:case 44:case 45:case 46:case 47: {
            int m=(op-42)%3; int ls[]={48,60,76},ss[]={40,52,64};Bytes d(ls[m]);
            if(m<2){put(d,16,1.f);put(d,20,1.f);put(d,28,0xffffffffu);put(d,32,9.9999997e37f);put(d,36,9.9999997e37f);}
            else {put(d,60,0xffffffffu);put(d,64,1.f);put(d,68,1.f);}
            if(minor<7) {i.resource=r.get<uint32_t>();auto b=r.take(ls[m]);d.assign(b.begin(),b.end());i.storedSize=ls[m];}
            else {
                i.storedSize=r.get<uint32_t>();i.resource=r.get<uint32_t>();Bytes s(ss[m]);
                if(m<2) {put(s,16,1.f);put(s,20,1.f);put(s,28,0xffffffffu);put(s,32,9.9999997e37f);put(s,36,9.9999997e37f);if(m==1){put(s,44,1.f);put(s,48,1.f);}}
                else {put(s,52,0xffffffffu);put(s,56,1.f);put(s,60,1.f);}
                s=padded(r,i.storedSize,std::move(s));
                if(m<2) {int dst[]={0,4,16,20,24,28,32,36},src[]={0,8,16,20,24,28,32,36};for(int n=0;n<8;n++)std::memcpy(d.data()+dst[n],s.data()+src[n],4);
                    d[40]=s[4];d[41]=s[12];d[42]=s[13];if(m==1)std::memcpy(d.data()+44,s.data()+40,12);}
                else {std::memcpy(d.data(),s.data(),8);d[72]=s[8];d[16]=s[9];d[36]=s[28];std::memcpy(d.data()+20,s.data()+12,16);
                    std::memcpy(d.data()+40,s.data()+32,16);std::memcpy(d.data()+56,s.data()+48,16);}
            }
            i.native=std::move(d);i.frame=at<int32_t>(i.native,0);i.layer=at<uint32_t>(i.native,4);
            i.params=drawDefaults();put(i.params,0,uint32_t(i.resource));put(i.params,4,uint16_t(i.frame));i.params[6]=i.native[m<2?40:72];
            put(i.params,8,at<uint32_t>(i.native,m<2?28:60));
            if(m<2) {put(i.params,16,at<float>(i.native,24));std::memcpy(i.params.data()+20,i.native.data()+16,8);std::memcpy(i.params.data()+28,i.native.data()+32,8);}
            else std::memcpy(i.params.data()+20,i.native.data()+64,8);
            i.hasParams=true;i.auxBytes=4;break;
        }
        case 48: {
            i.resource=r.get<uint32_t>();auto b=r.take(44);i.native.assign(b.begin(),b.end());i.layer=r.get<uint32_t>();
            if(minor<7) {b=r.take(8);i.native.insert(i.native.end(),b.begin(),b.end());}else i.auxBytes=4;
            i.native.push_back(r.get<uint8_t>());
            // DNF 1.9/minor 6 appends six zero bytes after the zoom flag.
            // Keep the wire bytes in Command::raw and the flag at native.back().
            if(v==19&&minor==6){
                auto extension=r.take(6);
                if(std::any_of(extension.begin(),extension.end(),[](uint8_t value){return value!=0;}))
                    throw Error("unsupported REP 1.9 text extension");
            }
            break;
        }
        case 50:r.take(24);break;
        case 51:case 52:r.take(2);break;
        case 53:r.take(6);break;
        case 55:case 56:r.take(8);break;
        case 57: {
            i.resource=r.get<uint32_t>();auto b=r.take(v<18?32:40);i.native.assign(b.begin(),b.end());
            i.native.resize(40);if(v<18){put(i.native,32,1.f);put(i.native,36,1.f);}
            i.frame=at<int32_t>(i.native,0);i.layer=at<uint32_t>(i.native,4);
            auto nc=r.get<uint64_t>(),nr=r.get<uint64_t>();if(nc>r.remaining()/4||nr>r.remaining()/4-nc)throw Error("truncated shader grid");
            r.take(size_t(nc+nr)*4);r.take(8);break;
        }
        case 58: {i.resource=r.get<uint32_t>();auto b=r.take(36);i.frame=at<int32_t>(b,0);break;}
        case 60:r.take(16);break;
        case 61:r.take(32);break;
        case 64:r.take(12);break;
        case 66:{auto b=r.take(1);i.native.assign(b.begin(),b.end());i.compatibilityIgnored=true;break;}
        default:throw Error("unimplemented opcode");
        }
        }catch(const Error& e){throw Error("opcode "+std::to_string(op)+" at byte "+std::to_string(opcodeOffset)+": "+e.what());}
        i.payloadBytes=uint32_t(r.pos-i.offset);c.auxBytes+=i.auxBytes;c.instructions.push_back(std::move(i));
    }
    return c;
}
static Header decodeHeader(std::span<const uint8_t> data,int v) {
    Header h;h.raw.assign(data.begin(),data.end());Reader r(data);
    while(r.remaining()) {
        auto tag=r.get<uint8_t>();
        switch(tag) {
        case 0:case 1:case 5:break;
        case 2: {auto b=r.take(16);std::memcpy(h.recorded.data(),b.data(),16);break;}
        case 3:h.format=r.get<uint8_t>();break;
        case 4:case 6:case 7:case 8:case 10:r.take(4);break;
        case 9:{auto n=r.get<uint32_t>();if(n>32)throw Error("too many header actors");r.take(n*(v<11?88:176));break;}
        case 11:{if(v<12)throw Error("viewport tag in old REP");h.viewportMode=r.get<uint8_t>();auto b=r.take(16);std::memcpy(h.dimensions.data(),b.data(),16);break;}
        case 12:{if(v<14)throw Error("extension tag in old REP");auto b=r.take(128);h.minor=at<uint16_t>(b,0);h.country=b[2];h.buildDate=at<uint32_t>(b,4);h.buildSeconds=at<uint32_t>(b,8);break;}
        case 13:if(v<15)throw Error("render mode tag in old REP");h.renderMode=r.get<uint8_t>();break;
        default:throw Error("unsupported header tag "+std::to_string(tag));
        }
    }return h;
}
static int64_t timeValue(int y,int m,int d,int seconds,int millis=0) {
    using namespace std::chrono;
    year_month_day date{year{y},month{unsigned(m)},day{unsigned(d)}};
    if(!date.ok())return 0;
    return duration_cast<milliseconds>(sys_days{date}.time_since_epoch()).count()+int64_t(seconds)*1000+millis;
}
static void migrate(ReplayData& r,const std::function<bool()>& cancelled) {
    const auto& t=r.header.recorded;
    auto recorded=timeValue(t[0],t[1],t[3],t[4]*3600+t[5]*60+t[6],t[7]);if(!recorded)return;
    auto date=r.header.buildDate;auto built=timeValue(date/10000,date/100%100,date%100,r.header.buildSeconds);
    bool legacy=r.version<=13;if(!legacy&&!built)return;
    for(size_t id=0;id<r.resources.size();++id) {
        checkCancelled(cancelled);
        auto key=canonical(r.resources[id]);int64_t best=INT64_MAX;const Migration* chosen=nullptr;
        for(const auto& rule:migrationTable) {
            if(rule.legacy!=legacy||key!=rule.source)continue;
            auto cutoff=timeValue(rule.date/10000,rule.date/100%100,rule.date%100,rule.seconds);
            auto force=rule.forceDate?timeValue(rule.forceDate/10000,rule.forceDate/100%100,rule.forceDate%100,rule.forceSeconds):0;
            bool ok=legacy?recorded<cutoff:(rule.country==r.header.country&&built<cutoff&&(!force||recorded<force));
            if(ok&&cutoff<best){best=cutoff;chosen=&rule;}
        }
        if(chosen){r.resources[id]=chosen->target;++r.migrations;}
    }
}
ReplayData::ReplayData(const std::filesystem::path& path,ReplayOptions requestedOptions,const std::function<bool()>& cancelled):options(requestedOptions) {
    auto data=readFile(path,cancelled);Reader r(data);auto checksum=r.get<uint32_t>(),size=r.get<uint32_t>();
    if(size!=data.size()-8)throw Error("invalid REP declared file length");
    uint32_t actualChecksum=0;
    for(size_t position=8;position<data.size();){
        checkCancelled(cancelled);auto length=std::min<size_t>(1048576,data.size()-position);
        actualChecksum=uint32_t(crc32(actualChecksum,data.data()+position,uInt(length)));position+=length;
    }
    if(checksum!=actualChecksum)throw Error("invalid REP payload CRC32");
    if(r.get<uint8_t>()!=1)throw Error("invalid REP version tag");
    versionBits=r.get<uint32_t>();
    constexpr std::array<uint32_t,10> registeredVersions{
        0x3f800000u,0x3f8ccccdu,0x3f99999au,0x3fa66666u,0x3fb33333u,
        0x3fc00000u,0x3fcccccdu,0x3fd9999au,0x3fe66666u,0x3ff33333u};
    auto registered=std::find(registeredVersions.begin(),registeredVersions.end(),versionBits);
    if(registered==registeredVersions.end()||
       (versionBits==0x3ff33333u&&options.profile!=ProtocolProfile::DnfCompatible)){
        std::array<uint8_t,4> bits{uint8_t(versionBits>>24),uint8_t(versionBits>>16),uint8_t(versionBits>>8),uint8_t(versionBits)};
        throw Error("unsupported REP version bits 0x"+hexBytes(bits));
    }
    version=10+int(registered-registeredVersions.begin());
    if(r.get<uint8_t>()!=0)throw Error("invalid REP header tag");
    header=decodeHeader(r.take(r.get<uint32_t>()),version);
    auto b=r.take(r.get<uint32_t>());compressedTimeline.assign(b.begin(),b.end());
    auto dict=inflateAll(r.take(r.get<uint32_t>()),cancelled);r.end();Reader d(dict);
    Bytes previous;int64_t largest=-1;auto count=d.get<uint32_t>();
    while(count--) {
        checkCancelled(cancelled);
        auto id=d.get<uint32_t>();auto n=version>=15?d.get<uint16_t>():d.get<uint32_t>();auto s=d.take(n);Bytes raw(s.begin(),s.end());
        if(dictionary.contains(id))throw Error("duplicate dictionary ID");
        if(n>largest)largest=n;else {if(previous.size()<n)throw Error("short XOR predecessor");for(size_t k=0;k<n;k++)raw[k]^=previous[k];}
        previous=raw;
        try{auto entry=dictionary.emplace(id,decodeCommand(std::move(raw),version,header.minor,options.profile));
            for(const auto& instruction:entry.first->second.instructions)hasCompatibilityIgnored|=instruction.compatibilityIgnored;}
        catch(const Error& e){throw Error("command "+std::to_string(id)+": "+e.what());}
    }
    count=d.get<uint32_t>();resources.reserve(count);resourceBytes.reserve(count);
    while(count--) {
        checkCancelled(cancelled);
        auto resourceId=resources.size();
        if(version>=15&&!d.get<uint8_t>()){resources.emplace_back();resourceBytes.emplace_back();continue;}
        auto n=version>=15?d.get<uint16_t>():d.get<uint32_t>();auto s=d.take(size_t(n)+1);
        if(s.back())throw Error("unterminated resource string");
        resourceBytes.emplace_back(s.begin(),s.end()-1);
        auto end=std::find(s.begin(),s.end(),0);auto text=std::string_view(reinterpret_cast<const char*>(s.data()),end-s.begin());
        if(options.decodeResourceStrings) {
            try{resources.push_back(utf8(wide(text,resourceCodePage(options,header))));}
            catch(const Error& e){throw Error("resource string "+std::to_string(resourceId)+" codepage "+std::to_string(resourceCodePage(options,header))+": "+e.what()+"; raw_hex="+hexBytes(resourceBytes.back()));}
        }else resources.emplace_back();
    }
    d.end();rawResources=resources;if(options.decodeResourceStrings)migrate(*this,cancelled);
    uint32_t max=0;for(auto& [id,c]:dictionary){checkCancelled(cancelled);max=std::max(max,id);}
    if(max<1000000){dense.resize(size_t(max)+1);for(auto& [id,c]:dictionary){checkCancelled(cancelled);dense[id]=&c;}}
    checkCancelled(cancelled);
}
Replay::Replay(std::shared_ptr<const ReplayData> data)
    :data_(std::move(data)),version(data_->version),versionBits(data_->versionBits),options(data_->options),header(data_->header),
     dictionary(data_->dictionary),rawResources(data_->rawResources),resources(data_->resources),resourceBytes(data_->resourceBytes),
     dense(data_->dense),migrations(data_->migrations),hasCompatibilityIgnored(data_->hasCompatibilityIgnored){rewind();}
Replay::Replay(const std::filesystem::path& path,ReplayOptions options,const std::function<bool()>& cancelled)
    :Replay(std::make_shared<ReplayData>(path,options,cancelled)){}
Replay::Replay(const Replay& source):Replay(source.data_){}
Replay::~Replay()=default;
size_t Replay::estimatedDataBytes() const {
    const auto& d=*data_;size_t bytes=sizeof(d)+d.compressedTimeline.capacity()+d.header.raw.capacity()+d.dense.capacity()*sizeof(const Command*);
    bytes+=d.dictionary.bucket_count()*sizeof(void*)+d.dictionary.size()*(sizeof(std::pair<const uint32_t,Command>)+2*sizeof(void*));
    for(const auto& [id,command]:d.dictionary){
        bytes+=command.raw.capacity()+command.instructions.capacity()*sizeof(Instruction);
        for(const auto& i:command.instructions)bytes+=i.native.capacity()+i.instances.capacity()*sizeof(std::array<int32_t,4>)+i.effect.floats.capacity()*sizeof(float)+i.effect.bits.capacity()*sizeof(uint32_t);
    }
    for(const auto* strings:{&d.resources,&d.rawResources}){bytes+=strings->capacity()*sizeof(std::string);for(const auto& text:*strings)bytes+=text.capacity()+1;}
    bytes+=d.resourceBytes.capacity()*sizeof(Bytes);for(const auto& resource:d.resourceBytes)bytes+=resource.capacity();return bytes;
}
ReplayCache::ReplayCache(std::shared_ptr<RetainedCache> cache,std::string domain)
    :cache_(cache?std::move(cache):std::make_shared<RetainedCache>()),prefix_("replay:"+std::to_string(domain.size())+":"+domain+":"){}
std::unique_ptr<Replay> ReplayCache::open(const std::filesystem::path& path,ReplayOptions options,const std::function<bool()>& cancelled){
    checkCancelled(cancelled);auto identity=fileIdentityKey(path);
    auto key=prefix_+identity+":"+std::to_string(int(options.profile))+":"+(options.resourceCodePage?std::to_string(*options.resourceCodePage):"auto")+":"+std::to_string(options.decodeResourceStrings);
    auto data=cache_->find<ReplayData>(key);checkCancelled(cancelled);
    if(data){if(fileIdentityKey(path)!=identity)throw Error("REP changed while loading");return std::unique_ptr<Replay>(new Replay(std::move(data)));}
    auto replay=std::make_unique<Replay>(path,options,cancelled);checkCancelled(cancelled);
    if(fileIdentityKey(path)!=identity)throw Error("REP changed while loading");
    cache_->insert<ReplayData>(std::move(key),replay->data_,replay->estimatedDataBytes());return replay;
}
void ReplayCache::clear(){cache_->erasePrefix(prefix_);}
void ReplayCache::trim(){cache_->trim();}
void Replay::rewind(){timeline_=std::make_unique<Timeline>(data_->compressedTimeline);ordinal_=0;}
void Replay::swapCursor(Replay& other){
    if(data_!=other.data_)throw Error("cannot exchange cursors from different replays");
    timeline_.swap(other.timeline_);std::swap(ordinal_,other.ordinal_);
}
const Command* Replay::command(uint32_t id) const {
    if(!dense.empty())return id<dense.size()?dense[id]:nullptr;
    auto it=dictionary.find(id);return it==dictionary.end()?nullptr:&it->second;
}
std::string Replay::path(int64_t id) const {return id>=0&&size_t(id)<resources.size()?resources[id]:std::string{};}
bool Replay::next(Scene& s,const std::function<bool()>& cancelled) {
    if(cancelled&&cancelled())return false;
    if(!timeline_->available())return false;
    s.timestamp=timeline_->get<int32_t>();s.ordinal=ordinal_++;auto n=timeline_->get<uint32_t>();
    auto read=[&](void* destination,size_t size){
        auto out=static_cast<uint8_t*>(destination);
        while(size){if(cancelled&&cancelled())return false;auto bytes=std::min(size,size_t(65536));timeline_->read(out,bytes);out+=bytes;size-=bytes;}
        return !(cancelled&&cancelled());
    };
    if(n%4)throw Error("non-DWORD scene ID array");s.ids.resize(n/4);if(!read(s.ids.data(),n))return false;
    n=timeline_->get<uint32_t>();s.aux.resize(n);if(!read(s.aux.data(),n))return false;
    uint64_t expected=0;size_t checked=0;for(auto id:s.ids){if((++checked&1023)==0&&cancelled&&cancelled())return false;if(auto c=command(id))expected+=c->auxBytes;}
    if(expected!=n)throw Error("scene auxiliary stream length mismatch at scene "+std::to_string(s.ordinal));
    return true;
}
Statistics Replay::validate(bool keep) {
    rewind();Statistics st;st.migrations=migrations;
    for(auto& [id,c]:dictionary)for(auto& i:c.instructions){st.dictionaryOpcodes[i.opcode]++;if(i.compatibilityIgnored)st.compatibilityIgnoredCommands++;}
    std::unordered_map<uint32_t,uint64_t> uses;Scene s;
    while(next(s)) {
        st.scenes++;st.references+=s.ids.size();st.auxBytes+=s.aux.size();if(keep)st.timestamps.push_back(s.timestamp);
        for(auto id:s.ids)uses[id]++;
    }
    for(auto [id,n]:uses)if(auto c=command(id))for(auto& i:c->instructions){st.opcodes[i.opcode]+=n;if(i.compatibilityIgnored)st.compatibilityIgnoredReferences+=n;}
    st.timelineCrc=timeline_->checksum;st.exactEof=true;return st;
}
}
