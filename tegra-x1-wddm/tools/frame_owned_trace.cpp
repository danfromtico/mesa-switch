// SPDX-License-Identifier: MIT
// Decode one closed Windows ETL. Ownership follows device/context creation
// for the process whose kernel process lifetime matches the game receipt.
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <tdh.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using U=unsigned long long;
static DWORD pid;
static U birth,records,invalid,owned_packets;
static bool process_seen, process_closed;
static std::set<U> devices,contexts;
struct Field { ULONG offset,size; };
using Layout=std::map<std::wstring,Field>;
using Key=std::tuple<USHORT,UCHAR,USHORT>;
static std::map<Key,Layout> layouts;
static const GUID dxg={0x802ec45a,0x1e99,0x4b83,{0x99,0x20,0x87,0xc9,0x82,0x77,0xba,0x9d}};
static const GUID process={0x22fb2cd6,0xe7b,0x422b,{0xa0,0xc7,0x2f,0xad,0x1f,0xd0,0xe7,0x16}};

static std::vector<BYTE> property(EVENT_RECORD *e,const wchar_t *name) {
    PROPERTY_DATA_DESCRIPTOR p{};p.PropertyName=(ULONGLONG)name;p.ArrayIndex=ULONG_MAX;
    ULONG width=0;if(TdhGetPropertySize(e,0,nullptr,1,&p,&width)!=ERROR_SUCCESS || !width || width>65536)return {};
    std::vector<BYTE> value(width);
    if(TdhGetProperty(e,0,nullptr,1,&p,width,value.data())!=ERROR_SUCCESS)return {};
    return value;
}
static U scalar(EVENT_RECORD *e,const wchar_t *name) {
    auto v=property(e,name);U result=0;
    if(v.empty()||v.size()>sizeof(result))return 0;
    std::memcpy(&result,v.data(),v.size());return result;
}
static Layout fixed_layout(EVENT_RECORD *e) {
    ULONG bytes=0;if(TdhGetEventInformation(e,0,nullptr,nullptr,&bytes)!=ERROR_INSUFFICIENT_BUFFER)return {};
    std::vector<BYTE> buf(bytes);auto *s=reinterpret_cast<TRACE_EVENT_INFO*>(buf.data());
    if(TdhGetEventInformation(e,0,nullptr,s,&bytes)!=ERROR_SUCCESS)return {};
    Layout out;ULONG off=0;auto raw=static_cast<const BYTE*>(e->UserData);
    for(ULONG i=0;i<s->TopLevelPropertyCount;++i) {
        auto &item=s->EventPropertyInfoArray[i];
        if(item.Flags&(PropertyStruct|PropertyParamLength|PropertyParamCount))return {};
        auto name=reinterpret_cast<const wchar_t*>(buf.data()+item.NameOffset);
        auto value=property(e,name);
        if(value.empty()||value.size()>8||off+value.size()>e->UserDataLength||
           std::memcmp(raw+off,value.data(),value.size()))return {};
        out[name]={off,static_cast<ULONG>(value.size())};off+=value.size();
    }
    return off==e->UserDataLength?out:Layout{};
}
static std::string utf8(const std::wstring &s) {
    const int len=WideCharToMultiByte(CP_UTF8,0,s.data(),(int)s.size(),nullptr,0,nullptr,nullptr);
    std::string out(len,0);WideCharToMultiByte(CP_UTF8,0,s.data(),(int)s.size(),out.data(),len,nullptr,nullptr);return out;
}
static void image_load(EVENT_RECORD *e) {
    if(scalar(e,L"ProcessID")!=pid)return;
    auto bytes=property(e,L"ImageName");if(bytes.size()<2)return;
    std::wstring path(bytes.size()/2,L'\0');memcpy(path.data(),bytes.data(),path.size()*2);
    size_t nul=path.find(L'\0');if(nul!=std::wstring::npos)path.resize(nul);
    // Keep every image for the requested process. The consumer binds module
    // paths/hashes to its frozen profile and checks the process lifetime;
    // a DXVK-only filename list silently discarded native ARM64X UMD events.
    wchar_t drive[MAX_PATH];if(QueryDosDeviceW(L"C:",drive,MAX_PATH)){
        size_t n=wcslen(drive);if(path.size()>n && !_wcsnicmp(path.c_str(),drive,n) && path[n]==L'\\')path=L"C:"+path.substr(n);
    }
    printf("I\t%llu\t%u\t%s\n",(U)e->EventHeader.TimeStamp.QuadPart,e->EventHeader.EventDescriptor.Id,utf8(path).c_str());
}
static void WINAPI consume(EVENT_RECORD *e) {
    ++records;const auto &h=e->EventHeader;auto id=h.EventDescriptor.Id;U t=(U)h.TimeStamp.QuadPart;
    if(IsEqualGUID(h.ProviderId,process)){
        if((id==1||id==2)&&scalar(e,L"ProcessID")==pid && scalar(e,L"CreateTime")==birth){
            if(id==1)process_seen=true;else process_closed=true;
            printf("P\t%llu\t%u\t%lu\t%llu\n",t,id,pid,birth);
        }
        if(id==5||id==6)image_load(e);
        return;
    }
    if(!IsEqualGUID(h.ProviderId,dxg))return;
    if(id!=27&&id!=28&&id!=30&&id!=31&&id!=178&&id!=244&&id!=175&&id!=177&&id!=180)return;
    Key key{id,h.EventDescriptor.Version,(USHORT)(h.Flags&(EVENT_HEADER_FLAG_32_BIT_HEADER|EVENT_HEADER_FLAG_64_BIT_HEADER))};
    auto entry=layouts.find(key);
    if(entry==layouts.end())entry=layouts.emplace(key,fixed_layout(e)).first;
    const Layout &layout=entry->second;
    auto value=[&](const wchar_t *name)->U {
        // TDH is authoritative when the fixed scalar schema was not verified.
        if(layout.empty())return scalar(e,name);
        auto found=layout.find(name);if(found==layout.end()){++invalid;return 0;}
        auto f=found->second;U v=0;if(f.offset+f.size>e->UserDataLength){++invalid;return 0;}
        memcpy(&v,(BYTE*)e->UserData+f.offset,f.size);return v;
    };
    if(id==27||id==28){
        if(value(L"hProcessId")!=pid)return;
        U dev=value(L"hDevice");if(!dev){++invalid;return;}
        if(id==27)devices.insert(dev);
        printf("D\t%llu\t%u\t%llx\n",t,id,dev);
        if(id==28)devices.erase(dev);
        return;
    }
    if(id==30||id==31){
        U dev=value(L"hDevice");if(!devices.count(dev))return;
        U ctx=value(L"hContext");if(!ctx){++invalid;return;}
        if(id==30)contexts.insert(ctx);
        printf("C\t%llu\t%u\t%llx\t%llx\t%llu\n",t,id,dev,ctx,value(L"NodeOrdinal"));
        if(id==31)contexts.erase(ctx);
        return;
    }
    U ctx=value(L"hContext");U alternate=id==175?value(L"hQueuePacketContext"):0;
    if(!contexts.count(ctx)&&!contexts.count(alternate))return;
    U seq=value((id==175||id==177)?L"ulQueueSubmitSequence":L"SubmitSequence");
    U dma=id==175?value(L"uliSubmissionId"):(id==177?value(L"uliCompletionId"):0);
    auto kind=id==244?0:value(L"PacketType");
    U flags=id==244?value(L"Flags"):(id==177?value(L"InterruptType"):(id==178?value(L"bPresent"):0));
    U error=id==180?(value(L"bPreempted")|(value(L"bTimeouted")<<1)):0;
    printf("Q\t%llu\t%u\t%llx\t%llx\t%llu\t%llu\t%llu\t%llu\t%llu\n",t,id,ctx,alternate,seq,dma,kind,flags,error);
    ++owned_packets;
}
int wmain(int argc,wchar_t **argv){
    if(argc!=4)return 2;pid=wcstoul(argv[2],nullptr,10);birth=_wcstoui64(argv[3],nullptr,10);
    EVENT_TRACE_LOGFILEW log{};log.LogFileName=argv[1];log.ProcessTraceMode=PROCESS_TRACE_MODE_EVENT_RECORD|PROCESS_TRACE_MODE_RAW_TIMESTAMP;log.EventRecordCallback=consume;
    TRACEHANDLE handle=OpenTraceW(&log);if(handle==INVALID_PROCESSTRACE_HANDLE)return 3;
    ULONG rc=ProcessTrace(&handle,1,nullptr,nullptr);CloseTrace(handle);
    printf("H\t%lu\t%llu\t%llu\t%llu\t%u\t%u\t%lu\t%lu\t%lld\n",rc,records,owned_packets,invalid,process_seen,process_closed,log.LogfileHeader.EventsLost,log.LogfileHeader.BuffersLost,log.LogfileHeader.PerfFreq.QuadPart);
    return rc || !records;
}

