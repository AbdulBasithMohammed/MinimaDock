#include "windows/audio_mixer.h"
#include "platform/com_ptr.h"
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <shlobj.h>
#include <propsys.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <cwctype>

namespace minima {
namespace {
// Declared here so no extra GUID library or INITGUID is needed.
constexpr PROPERTYKEY device_friendly_name{{0xa45c254e,0xdf1c,0x4efd,{0x80,0x20,0x67,0xd1,0x46,0xa8,0x50,0xe0}},14};
constexpr PROPERTYKEY file_description{{0x0cef7d53,0xfa64,0x11d1,{0xa2,0x03,0x00,0x00,0xf8,0x1f,0xed,0xee}},3};

// New sessions only reach a session enumerator once someone listens for them;
// the callback just asks the GUI to refresh (wParam 1).
class SessionNotifier final : public IAudioSessionNotification {
    std::atomic<ULONG> references{1};
    std::atomic<HWND> window;
public:
    explicit SessionNotifier(HWND window):window(window){}
    void detach(){window=nullptr;}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** result) override {
        if(!result)return E_POINTER;
        if(id==__uuidof(IUnknown)||id==__uuidof(IAudioSessionNotification)){*result=static_cast<IAudioSessionNotification*>(this);AddRef();return S_OK;}
        *result=nullptr;return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override{return ++references;}
    ULONG STDMETHODCALLTYPE Release() override{const auto count=--references;if(!count)delete this;return count;}
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl*) override {
        if(const auto w=window.load())PostMessageW(w,mixer_changed_message,1,0);return S_OK;
    }
};
std::wstring process_path(DWORD pid) {
    if(!pid)return {};
    const auto process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);if(!process)return {};
    std::wstring path(32768,L'\0');DWORD size=static_cast<DWORD>(path.size());
    if(!QueryFullProcessImageNameW(process,0,path.data(),&size))size=0;
    CloseHandle(process);path.resize(size);return path;
}
std::wstring shell_string(const std::wstring& path,const PROPERTYKEY& key) {
    ComPtr<IShellItem2> item;wchar_t* value=nullptr;std::wstring text;
    if(SUCCEEDED(SHCreateItemFromParsingName(path.c_str(),nullptr,IID_PPV_ARGS(item.put())))&&SUCCEEDED(item->GetString(key,&value))&&value)text=value;
    CoTaskMemFree(value);return text;
}
std::wstring program_name(const std::wstring& path,const std::wstring& session_name) {
    static std::map<std::wstring,std::wstring> cache;
    if(const auto found=cache.find(path);found!=cache.end())return found->second;
    auto name=shell_string(path,file_description);
    // Session names like "@%SystemRoot%\\...,-5875" are resource references.
    if(name.empty()&&!session_name.empty()&&session_name.front()!=L'@')name=session_name;
    if(name.empty()) {
        name=std::filesystem::path(path).stem().wstring();
        if(!name.empty())name.front()=static_cast<wchar_t>(std::towupper(name.front()));
    }
    if(cache.size()>=128)cache.clear();
    cache.emplace(path,name);return name;
}
}

struct AudioMixer::Impl {
    mutable std::mutex mutex;std::condition_variable wake;std::thread worker;
    HWND notify=nullptr;bool stopping=false,refresh_wanted=false;
    std::map<std::wstring,float> levels;std::map<std::wstring,bool> mutes;
    std::vector<MixerApp> apps;std::wstring device;

    void run() {
        const auto apartment=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        {
            ComPtr<IMMDeviceEnumerator> devices;ComPtr<IAudioSessionManager2> manager;std::wstring bound;
            auto* notifier=new SessionNotifier(notify);bool registered=false;
            // The volumes of each program's sessions, from the latest refresh.
            std::map<std::wstring,std::vector<ComPtr<ISimpleAudioVolume>>> groups;
            CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_INPROC_SERVER,__uuidof(IMMDeviceEnumerator),reinterpret_cast<void**>(devices.put()));
            const auto unbind=[&]{if(manager&&registered)manager->UnregisterSessionNotification(notifier);registered=false;manager.reset();groups.clear();};
            for(;;) {
                bool refreshing=false;std::map<std::wstring,float> new_levels;std::map<std::wstring,bool> new_mutes;
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock,[&]{return stopping||refresh_wanted||!levels.empty()||!mutes.empty();});
                    if(stopping)break;
                    refreshing=std::exchange(refresh_wanted,false);new_levels.swap(levels);new_mutes.swap(mutes);
                }
                // Changes first, so the snapshot that follows already shows them.
                for(const auto& [key,value]:new_levels)if(const auto g=groups.find(key);g!=groups.end())for(const auto& v:g->second) {
                    v->SetMasterVolume(value,nullptr);
                    // Raising an app's level is an explicit request to hear it again.
                    BOOL muted=FALSE;if(value>0&&SUCCEEDED(v->GetMute(&muted))&&muted)v->SetMute(FALSE,nullptr);
                }
                for(const auto& [key,value]:new_mutes)if(const auto g=groups.find(key);g!=groups.end())for(const auto& v:g->second)v->SetMute(value,nullptr);
                if(!refreshing||!devices)continue;
                // Follow the default playback device.
                std::wstring id,name;ComPtr<IMMDevice> endpoint;
                if(SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender,eMultimedia,endpoint.put()))&&endpoint) {
                    wchar_t* raw=nullptr;if(SUCCEEDED(endpoint->GetId(&raw))&&raw)id=raw;CoTaskMemFree(raw);
                    ComPtr<IPropertyStore> properties;PROPVARIANT value{};
                    if(SUCCEEDED(endpoint->OpenPropertyStore(STGM_READ,properties.put()))&&SUCCEEDED(properties->GetValue(device_friendly_name,&value))&&value.vt==VT_LPWSTR&&value.pwszVal)name=value.pwszVal;
                    PropVariantClear(&value);
                }
                if(id!=bound||!manager) {
                    unbind();bound=id;
                    if(endpoint&&SUCCEEDED(endpoint->Activate(__uuidof(IAudioSessionManager2),CLSCTX_INPROC_SERVER,nullptr,reinterpret_cast<void**>(manager.put())))&&manager)
                        registered=SUCCEEDED(manager->RegisterSessionNotification(notifier));
                }
                std::vector<MixerApp> found;groups.clear();
                ComPtr<IAudioSessionEnumerator> sessions;int count=0;
                if(manager&&SUCCEEDED(manager->GetSessionEnumerator(sessions.put()))&&sessions&&SUCCEEDED(sessions->GetCount(&count)))
                for(int i=0;i<count;++i) {
                    ComPtr<IAudioSessionControl> control;ComPtr<IAudioSessionControl2> session;ComPtr<ISimpleAudioVolume> volume;
                    if(FAILED(sessions->GetSession(i,control.put()))||!control)continue;
                    if(FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2),reinterpret_cast<void**>(session.put())))||!session)continue;
                    if(FAILED(control->QueryInterface(__uuidof(ISimpleAudioVolume),reinterpret_cast<void**>(volume.put())))||!volume)continue;
                    AudioSessionState state=AudioSessionStateExpired;
                    if(FAILED(session->GetState(&state))||state==AudioSessionStateExpired)continue;
                    const bool system=session->IsSystemSoundsSession()==S_OK;
                    std::wstring key,label;
                    if(system){key=L"system";label=L"System sounds";}
                    else {
                        DWORD pid=0;session->GetProcessId(&pid);
                        key=process_path(pid);if(key.empty())continue; // Gone, or not ours to see.
                        wchar_t* raw=nullptr;std::wstring session_name;if(SUCCEEDED(control->GetDisplayName(&raw))&&raw)session_name=raw;CoTaskMemFree(raw);
                        label=program_name(key,session_name);
                    }
                    float level=1;BOOL muted=FALSE;volume->GetMasterVolume(&level);volume->GetMute(&muted);
                    auto app=std::find_if(found.begin(),found.end(),[&](const MixerApp& a){return a.key==key;});
                    if(app==found.end()){found.push_back({key,label,level,muted!=FALSE,false,system});app=found.end()-1;}
                    else app->muted=app->muted&&muted!=FALSE;
                    app->active=app->active||state==AudioSessionStateActive;
                    groups[key].push_back(std::move(volume));
                }
                // Stable order (rows never jump while you use them); system sounds last.
                std::sort(found.begin(),found.end(),[](const MixerApp& a,const MixerApp& b){
                    if(a.system!=b.system)return b.system;
                    const auto c=_wcsicmp(a.name.c_str(),b.name.c_str());return c!=0?c<0:a.key<b.key;
                });
                {std::lock_guard lock(mutex);apps=std::move(found);device=name;}
                PostMessageW(notify,mixer_changed_message,0,0);
            }
            unbind();notifier->detach();notifier->Release();
        }
        if(SUCCEEDED(apartment))CoUninitialize();
    }
};
AudioMixer::AudioMixer():impl_(std::make_unique<Impl>()){}
AudioMixer::~AudioMixer(){stop();}
void AudioMixer::start(HWND notify) {
    stop();auto& i=*impl_;
    std::lock_guard lock(i.mutex);i.notify=notify;i.stopping=false;i.refresh_wanted=true;
    i.worker=std::thread([&i]{i.run();});
}
void AudioMixer::stop() {
    auto& i=*impl_;
    {std::lock_guard lock(i.mutex);i.stopping=true;}
    i.wake.notify_one();if(i.worker.joinable())i.worker.join();
    std::lock_guard lock(i.mutex);i.levels.clear();i.mutes.clear();i.refresh_wanted=false;
}
void AudioMixer::refresh(){{std::lock_guard lock(impl_->mutex);impl_->refresh_wanted=true;}impl_->wake.notify_one();}
std::vector<MixerApp> AudioMixer::snapshot() const{std::lock_guard lock(impl_->mutex);return impl_->apps;}
std::wstring AudioMixer::device_name() const{std::lock_guard lock(impl_->mutex);return impl_->device;}
void AudioMixer::set_level(const std::wstring& key,float value) {
    {
        std::lock_guard lock(impl_->mutex);impl_->levels[key]=std::clamp(value,0.0f,1.0f);
        // Raising the level unmutes; a mute still queued from before must not undo that.
        if(value>0)impl_->mutes.erase(key);
    }
    impl_->wake.notify_one();
}
void AudioMixer::set_muted(const std::wstring& key,bool value) {
    {std::lock_guard lock(impl_->mutex);impl_->mutes[key]=value;}impl_->wake.notify_one();
}
}
