#pragma once
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <map>
#include <optional>
#include "veyra/source/CaptureFrameRate.h"
#include "veyra/source/CaptureColorOverride.h"
#include "veyra/source/CaptureCardSource.h"

namespace veyra::ui {
struct CapturePreferences {
    std::wstring videoPath,formatKey,audioPath;
    int audioMode=-1;
    unsigned colorOverride=0;
    // N3: the one-time "this format is high cost" hint was already shown.
    bool formatHintDismissed=false;
    double requestedFps=0;
    std::map<std::wstring,unsigned> deviceColors;
    unsigned audioChannels=0;
    unsigned colorForDevice(const std::wstring& device)const {
        const auto found=deviceColors.find(device);
        return found!=deviceColors.end()?found->second:device==videoPath?colorOverride:0;
    }
};
class CapturePreferenceStore {
    std::filesystem::path path_;
public:
    explicit CapturePreferenceStore(std::filesystem::path folder):path_(std::move(folder)/"capture-preferences.v1"){}
    // CertiFried build: nullopt when the file exists but cannot be read or parsed;
    // a missing file is valid (defaults). load() keeps its behaviour.
    std::optional<CapturePreferences> tryLoad()const {
        std::error_code missing;
        if(!std::filesystem::exists(path_,missing))return missing?std::nullopt:std::optional<CapturePreferences>(CapturePreferences{});
        std::ifstream file(path_,std::ios::binary|std::ios::ate);
        if(!file)return std::nullopt;
        const std::streamoff size=file.tellg();
        if(size<=0||size>65536||size%sizeof(wchar_t))return std::nullopt;
        std::wstring data(size_t(size)/sizeof(wchar_t),0);file.seekg(0);
        if(!file.read(reinterpret_cast<char*>(data.data()),size))return std::nullopt;
        std::wistringstream in(data);std::wstring magic;int version=0;CapturePreferences result;
        if(!(in>>magic>>version>>std::quoted(result.videoPath)>>std::quoted(result.formatKey)>>result.audioMode>>std::quoted(result.audioPath)>>result.colorOverride)||
           magic!=L"VEYRA_CAPTURE"||(version<1||version>5)||!validAudioMode(result.audioMode)||!source::validCaptureColorOverride(result.colorOverride))return std::nullopt;
        if(version>=2){int dismissed=0;if(!(in>>dismissed)||(dismissed!=0&&dismissed!=1))return std::nullopt;result.formatHintDismissed=dismissed!=0;}
        if(version>=3&&(!(in>>result.requestedFps)||!source::validCaptureFrameRate(result.requestedFps)))return std::nullopt;
        if(version>=4){unsigned count=0;if(!(in>>count)||count>128)return std::nullopt;for(unsigned i=0;i<count;++i){std::wstring device;unsigned color=0;if(!(in>>std::quoted(device)>>color)||device.empty()||!source::validCaptureColorOverride(color)||!result.deviceColors.emplace(device,color).second)return std::nullopt;}}
        if(version==5&&(!(in>>result.audioChannels)||!validAudioChannels(result.audioMode,result.audioChannels)))return std::nullopt;
        in>>std::ws;if(!in.eof())return std::nullopt;return result;
    }
    CapturePreferences load()const {return tryLoad().value_or(CapturePreferences{});}
    bool save(const CapturePreferences& p)const {
        if(!validAudioMode(p.audioMode)||!validAudioChannels(p.audioMode,p.audioChannels)||!source::validCaptureColorOverride(p.colorOverride)||!source::validCaptureFrameRate(p.requestedFps)||p.deviceColors.size()>128)return false;
        std::error_code ec;std::filesystem::create_directories(path_.parent_path(),ec);if(ec)return false;
        std::wostringstream out;out<<L"VEYRA_CAPTURE "<<(p.audioChannels?5:4)<<L'\n'<<std::quoted(p.videoPath)<<L' '<<std::quoted(p.formatKey)<<L' '<<p.audioMode<<L' '<<std::quoted(p.audioPath)<<L' '<<p.colorOverride<<L' '<<(p.formatHintDismissed?1:0)<<L' '<<std::setprecision(12)<<p.requestedFps<<L'\n';
        out<<p.deviceColors.size()<<L'\n';
        for(const auto& [device,color]:p.deviceColors){if(device.empty()||!source::validCaptureColorOverride(color))return false;out<<std::quoted(device)<<L' '<<color<<L'\n';}
        if(p.audioChannels)out<<p.audioChannels<<L'\n';
        const auto data=out.str();if(data.size()>65536/sizeof(wchar_t))return false;const DWORD bytes=DWORD(data.size()*sizeof(wchar_t));
        auto tmp=path_;tmp+=L".tmp-"+std::to_wstring(GetCurrentProcessId());
        HANDLE file=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);if(file==INVALID_HANDLE_VALUE)return false;
        DWORD written=0;bool ok=WriteFile(file,data.data(),bytes,&written,nullptr)&&written==bytes&&FlushFileBuffers(file);CloseHandle(file);
        ok=ok&&MoveFileExW(tmp.c_str(),path_.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
        if(!ok)DeleteFileW(tmp.c_str());
        return ok;
    }
private:
    static bool validAudioChannels(int mode,unsigned channels) {
        return !channels || (source::validCaptureAudioChannels(channels) && (mode==0 || mode==source::kCaptureAudioFromVideoDevice));
    }
    static bool validAudioMode(int mode) {
        return mode == 0 || mode == source::kCaptureAudioDisabled ||
               source::captureAudioIsEmbedded(mode) || source::captureAudioIsWasapi(mode);
    }
};
}
