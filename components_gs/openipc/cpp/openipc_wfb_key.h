#pragma once

#include <future>
#include <string>

namespace gs::openipc
{

//===================================================================================
//===================================================================================
// A bounded binary file from the platform picker, or a message for the Link menu.
struct WfbKeyInput
{
    std::string bytes;
    std::string error;
};

//===================================================================================
//===================================================================================
// Keeps the packaged key separate from the user's optional gs.key override.
struct WfbKeyFiles
{
    std::string custom;
    std::string bundled;

    std::string activePath() const;
    bool usesCustomKey() const;
    std::string install(const std::string& bytes) const;
    std::string restore() const;
};

std::future<WfbKeyInput> pickWfbKey();

#ifdef __ANDROID__
bool consumeWfbKeyRequest();
void finishWfbKeyRequest(WfbKeyInput input);
#else
WfbKeyInput readUsbKey(const std::string& directory);
#endif

}
