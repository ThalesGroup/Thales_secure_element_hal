/*****************************************************************************
 * Copyright ©2017-2023 Gemalto – a Thales Company. All rights Reserved.
 *
 * This copy is licensed under the Apache License, Version 2.0 (the "License");
 * You may not use this file except in compliance with the License.
 * You may obtain a copy of the License at:
 *     http://www.apache.org/licenses/LICENSE-2.0 or https://www.apache.org/licenses/LICENSE-2.0.html
 *
 * Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and limitations under the License.

 ****************************************************************************/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <variant>
#include <ctype.h>
#include <inttypes.h>
#include <errno.h>
#include <getopt.h>
#include <libgen.h>
#include <signal.h>
#include <limits.h>
#include <log/log.h>
#include <android-base/properties.h>
#include <android-base/chrono_utils.h>
#include <android-base/parseint.h>
#include <private/android_filesystem_config.h>
#include <dlfcn.h>
#include <chrono>
#include <thread>

#include "SecureElement.h"

#define VENDOR_LIB_PATH "/vendor/lib64/"
#define VENDOR_LIB_EXT ".so"


namespace se {

#ifndef BASIC_CHANNEL
#define BASIC_CHANNEL 0x00
#endif

#ifndef LOG_HAL_LEVEL
#define LOG_HAL_LEVEL 4
#endif

#ifndef SUCCESS
#define SUCCESS 0
#endif

#ifndef MAX_AID_LEN
#define MAX_AID_LEN 16
#endif

#ifndef MAX_APDU_SIZE
#define MAX_APDU_SIZE 65536
#endif

uint8_t _getResponse[5] = {0x00, 0xC0, 0x00, 0x00, 0x00};
uint8_t _openChannel[5] = {0x00, 0x70, 0x00, 0x00, 0x01};
uint8_t _closeChannel[5] = {0x00, 0x70, 0x80, 0x00, 0x00};

bool debug_log_enabled = false;

const std::string propertySEHalLock_ = "persist.vendor.sehal.lock";
const std::string propertySEHalLockDuration_ = "persist.vendor.sehal.lock_duration";
const std::string propertySEHalLockUID_ = "persist.vendor.sehal.lock_uid";

const uint8_t defaultLockDuration_ = 5; // 5 seconds

// Using Mutex to protect SecureElement API call & to synchronize notification thread execution
std::mutex mutexApi_; // to protect call to public API
std::mutex mutexNotifyThread_; // to prevent multiple thread in // for sending notification

//////////////////////////////////////
// LockGuard for the SecureElement API
class SecureElementApiLockGuard
{
    private:
        std::lock_guard<std::mutex> lock_;

    public:
        SecureElementApiLockGuard( std::mutex& mutex)
            : lock_(mutex)
        {
            ALOGD("SecureElement: SecureElement API locked");
        }

        ~SecureElementApiLockGuard()
        {
            ALOGD("SecureElement: unlock SecureElement API ...");
        }

        SecureElementApiLockGuard(const SecureElementApiLockGuard&) = delete;
        SecureElementApiLockGuard& operator=(const SecureElementApiLockGuard&) = delete;
};

//////////////////////////////////////
// LockGuard used by notification thread (only one thread executed at a time)
class NotificationThreadLockGuard
{
    private:
        std::lock_guard<std::mutex> lock_;

    public:
        NotificationThreadLockGuard( std::mutex& mutex)
            : lock_(mutex)
        {
            ALOGD("SecureElement: notification thread locked");
        }

        ~NotificationThreadLockGuard()
        {
            ALOGD("SecureElement: notification thread unlocked ...");
        }

        NotificationThreadLockGuard(const NotificationThreadLockGuard&) = delete;
        NotificationThreadLockGuard& operator=(const NotificationThreadLockGuard&) = delete;
};



uint32_t SecureElement::lastIdValue_ = 0; // Initial value

SecureElement::SecureElement(const char* ese_name)
    :callerDeathRecipient_(AIBinder_DeathRecipient_new(onCallerDied)) {
    ALOGI("SecureElement:%s -- begin", __func__);

    // Required to avoid Android runtime abort when linkToDeath is called with a non-null cookie.
    AIBinder_DeathRecipient_setOnUnlinked(callerDeathRecipient_.get(), onCookieUnlinked);

    ctx = nullptr;

    config_filename = CONFIG_FILE;

    start_time = duration_cast<std::chrono::seconds>( android::base::boot_clock::now().time_since_epoch()).count();

    ALOGI("SecureElement:%s -- end", __func__);
}

SecureElement::~SecureElement()
{
    ALOGD("SecureElement:%s start", __func__);

    ALOGD("SecureElement:%s Cleanup resources ...", __func__);
    const SecureElementApiLockGuard lockApi(mutexApi_);

    // Close all opened channel
    if( !channelOpened_.empty() )
    {
        ALOGD("SecureElement:%s Closing opened channel ...", __func__);
        for( auto it = channelOpened_.begin(); it != channelOpened_.end();)
        {
            auto channelNumber = it->first;
            auto aid = it->second.aid_;
            auto pid = it->second.pid_;
            auto uid = it->second.uid_;

            ALOGI("SecureElement:%s Channel #%d not closed (PID:%d, UID:%d, AID:%s) -> close it ...", __func__, channelNumber, pid, uid, convertHexaToString(aid).c_str());
            if( internalCloseChannel(channelNumber, false) == SUCCESS)
            {
                ALOGI("SecureElement:%s Channel #%d closed", __func__, channelNumber);
                it = channelOpened_.erase(it);
            }
            else
            {
                ALOGW("SecureElement:%s Unable to Channel #%d", __func__, channelNumber);
                it ++;
            }
        }
    }

    ALOGD("SecureElement:%s cleanup caller list...", __func__);
    for (auto it = callers_.begin(); it != callers_.end(); ) {
        // Do not call unlinkToDeath here: linkCookie_ may already be freed by onCookieUnlinked().
        // Remaining live links are cleaned up by callerDeathRecipient_ implicit destruction.
        it = callers_.erase(it);
    }

    ALOGD("SecureElement:%s terminated", __func__);
}

// Manage end of life of application caller
void SecureElement::onCallerDied(void* ptrCookie)
{
    ALOGD("SecureElement:%s start", __func__);

    const auto* spCookie = static_cast<const std::shared_ptr<DeathCookie>*>(ptrCookie);
    if (spCookie == nullptr)
    {
        ALOGW("SecureElement:%s ptrCookie is null, nothing to do", __func__);
        ALOGD("SecureElement:%s terminated", __func__);
        return;
    }

    // Copy the shared_ptr to keep DeathCookie alive for this function's scope,
    // even if CallerInfo is concurrently erased by the notifyAll dead-binder path.
    const std::shared_ptr<DeathCookie> deathCookie = *spCookie;
    if (deathCookie == nullptr)
    {
        ALOGW("SecureElement:%s deathCookie is null, nothing to do", __func__);
        ALOGD("SecureElement:%s terminated", __func__);
        return;
    }

    pid_t    callerPid = deathCookie->pid_;
    uid_t    callerUid = deathCookie->uid_;
    uint32_t callerId  = deathCookie->callerId_;

    ALOGI("SecureElement:%s caller PID=%d UID=%d (clientId #%u) died", __func__, callerPid, callerUid, callerId);

    // Capture weak_ptr: lock() returns nullptr after SecureElement is destroyed,
    // preventing cleanupCaller() from running on a dead object.
    const std::weak_ptr<SecureElement> weakSelf = deathCookie->weakSelf_;

    std::thread([weakSelf, callerId, callerPid, callerUid]() {
        ALOGD("SecureElement: Starting dedicated thread to cleanup resource of dead application (clientId #%u)", callerId);
        const SecureElementApiLockGuard lockApi(mutexApi_);
        auto self = weakSelf.lock();
        if (self != nullptr)
            self->cleanupCaller(callerId, callerPid, callerUid);
        else
            ALOGW("SecureElement: cleanup thread: SecureElement already destroyed, skip");
    }).detach();

    ALOGD("SecureElement:%s terminated", __func__);
}

// Sole owner responsible for freeing the heap linkCookie_ passed to AIBinder_linkToDeath().
// Fires after onCallerDied() returns or after AIBinder_DeathRecipient_delete().
void SecureElement::onCookieUnlinked(void* ptrCookie)
{
    ALOGD("SecureElement:%s start", __func__);
    delete static_cast<std::shared_ptr<DeathCookie>*>(ptrCookie);
    ALOGD("SecureElement:%s terminated", __func__);
}

void SecureElement::cleanupCaller(uint32_t callerId, pid_t callerPid, uid_t callerUid)
{
    ALOGD("SecureElement:%s start", __func__);

    ALOGI("SecureElement:%s searching data for callerId #%u ...", __func__, callerId);
    for( auto it = callers_.begin(); it != callers_.end(); )
    {
        if( it->deathCookie_->callerId_ == callerId)
        {
            ALOGI("SecureElement:%s erasing data for callerId #%u (PID:%d, UID:%d)", __func__, callerId, it->deathCookie_->pid_, it->deathCookie_->uid_ );
            // Do not call unlinkToDeath: binder is dead so the link was already removed,
            // and linkCookie_ may have been freed by onCookieUnlinked() already.
            it = callers_.erase(it);
            break;
        }
        else
            ++ it;
    }

    // Check if application caller have or not other entries (to known if application caller is terminated)
    ALOGI("SecureElement:%s Searching remaining entry for PID:%d", __func__, callerPid);
    uint16_t countRemainingEntry = 0;
    for( auto it = callers_.begin(); it != callers_.end(); ++it)
    {
        if( it->deathCookie_->pid_ == callerPid)
        {
            ALOGV("SecureElement:%s entry found with callerId #%u for PID:%d", __func__, it->deathCookie_->callerId_, callerPid);
            countRemainingEntry ++;
        }
    }

    if( countRemainingEntry == 0 )
    {
        ALOGD("SecureElement:%s No entry found for PID:%d => caller application terminated", __func__, callerPid);

        if( callerUid == AID_SECURE_ELEMENT)
            ALOGI("SecureElement:%s SEUpdate application terminated", __func__);
        else if( callerUid == AID_JC_WEAVER)
            ALOGI("SecureElement:%s Weaver application terminated", __func__);
        else if( callerUid == AID_JC_STRONGBOX)
            ALOGI("SecureElement:%s StrongBox application terminated", __func__);


        // Seach channel opened by application terminated
        for( auto it = channelOpened_.begin(); it != channelOpened_.end();)
        {
            if( it->second.pid_ == callerPid)
            {
                auto channelNumber = it->first;
                auto aid = it->second.aid_;

                ALOGI("SecureElement:%s Channel #%d not closed (AID:%s) -> close it ...", __func__, channelNumber, convertHexaToString(aid).c_str());
                if( internalCloseChannel(channelNumber, false) == SUCCESS)
                {
                    ALOGI("SecureElement:%s Channel #%d closed", __func__, channelNumber);
                    it = channelOpened_.erase(it);
                }
                else
                {
                    ALOGW("SecureElement:%s Unable to close Channel #%d", __func__, channelNumber);
                    it ++;
                }
            }
            else
                it ++;
        }
    }
    else
    {
        ALOGI("SecureElement:%s %d entry found for PID:%d => no potential channel cleanup", __func__, countRemainingEntry, callerPid);
    }

    ALOGD("SecureElement:%s terminated", __func__);
}

int SecureElement::resetSE(){
    int n;

    ALOGD("SecureElement:%s thalesEse_reset start", __func__);

#ifndef LEGACY
    n = thalesEse_reset(ctx);
    if (n >= 0) {
        ALOGD("SecureElement:%s Reset Successfull\n", __func__);
        channelOpened_.clear();
    } else {
        ALOGE("SecureElement:%s Failed to reset\n", __func__);
    }
#else
    n = thalesEse_reset(ctx, atr, sizeof(atr));
    if (n >= 0) {
        atr_size = n;
        ALOGD("SecureElement:%s received ATR of %d bytes\n", __func__, n);
        dump_bytes("ATR: ", atr, n);
        channelOpened_.clear();
    } else {
        ALOGE("SecureElement:%s Failed to reset and get ATR: %s\n", __func__, strerror(errno));
    }
#endif // LEGACY

    return n;
}

#ifndef LEGACY
int SecureElement::cipRequest(){

    ALOGD("SecureElement:%s thalesEse_cip start", __func__);

    int n = thalesEse_cip(ctx, atr, sizeof(atr));
    if (n >= 0) {
        atr_size = n;

        ALOGD("SecureElement:%s received ATR (CIP) of %d bytes\n", __func__, n);
        dump_bytes("ATR (CIP): ", atr, n);
        channelOpened_.clear();
    } else {
        ALOGE("SecureElement:%s Failed to reset and get ATR (CIP): %s\n", __func__, strerror(errno));
    }

    return n;
}
#endif // LEGACY

bool SecureElement::isHalLocked(uid_t callerUid){

    ALOGD("SecureElement:%s checking if application caller shall be blocked...", __func__);
    bool accessLocked = true;

    const char* ptrSid = AIBinder_getCallingSid();
    ALOGD("SecureElement:%s caller SID : %s", __func__, ptrSid ? ptrSid : "(null)");

    if(lockUID_.has_value() && callerUid == lockUID_.value())
    {
        if( callerUid == AID_ROOT)
            ALOGD("SecureElement:%s Called by SE Update Agent (ROOT)", __func__);
        else
            ALOGD("SecureElement:%s Called by SE Update Agent", __func__);

        return false;
    }

    ALOGI("SecureElement:%s Checking properties (caller is not SE Update Agent)...", __func__);
    std::optional<int> lock = getPropertyValue(propertySEHalLock_);
    std::optional<int> lockDuration = getPropertyValue(propertySEHalLockDuration_);

    if( lock.has_value() && lockDuration.has_value())
    {
        ALOGD("SecureElement:%s property[%s]=%d", __func__, propertySEHalLock_.c_str(), lock.value());
        ALOGD("SecureElement:%s property[%s]=%d", __func__, propertySEHalLockDuration_.c_str(), lockDuration.value());

        if( lock.value() == 1 && lockDuration.value() > 0)
        {
            int64_t now = duration_cast<std::chrono::seconds>(android::base::boot_clock::now().time_since_epoch()).count();
            if (now >= start_time + lockDuration.value())
            {
                ALOGD("SecureElement:%s SE HAL access not locked (lock duration exceeded)", __func__);
                accessLocked = false;
            }
            else
            {
                ALOGI("SecureElement:%s SE HAL access locked (lock duration not yet exceeded)", __func__);
            }
        }
        else
        {
            ALOGD("SecureElement:%s SE HAL access not locked (lock deactivated by flag)", __func__);
            accessLocked = false;
        }
    }
    else
    {
        if( !lock.has_value())
            ALOGW("SecureElement:%s property[%s] is undefined, empty or not an integer", __func__, propertySEHalLock_.c_str());

        if( !lockDuration.has_value())
            ALOGW("SecureElement:%s property[%s] is undefined, empty or not an integer", __func__, propertySEHalLockDuration_.c_str());
        accessLocked = false;
    }

    return accessLocked;
}

ScopedAStatus SecureElement::_selectAID(const std::vector<uint8_t>& aid, uint8_t p2, size_t channelNumber, std::vector<uint8_t>& response)
{
    /*Start Sending select command after Manage Channel is successful.*/
    ALOGD("SecureElement:%s Sending selectApdu", __func__);

    size_t ext_channelNumber = 0xff;
    if(channelNumber > 0x03) {
        ext_channelNumber = 0x40 + channelNumber - 0x04;
    } else {
        ext_channelNumber = channelNumber;
    }

    int mSecureElementStatus = IOERROR;

    std::vector<uint8_t> cmdApdu;
    std::vector<uint8_t> respApdu(MAX_APDU_SIZE);

    int resp_len = 0;
    int getResponseOffset = 0;
    uint16_t sw = 0;


    cmdApdu.push_back(ext_channelNumber);
    cmdApdu.push_back(0xA4);
    cmdApdu.push_back(0x04);
    cmdApdu.push_back(p2);
    cmdApdu.push_back(aid.size());
    cmdApdu.insert(cmdApdu.end(), aid.begin(), aid.end());
    cmdApdu.push_back(0x00);

send:
    //reset
    resp_len = 0;
    respApdu.resize(MAX_APDU_SIZE);

    dump_bytes("CMD: ", cmdApdu.data(), cmdApdu.size());
    resp_len = thalesEse_apdu_transmit(ctx, cmdApdu.data(), cmdApdu.size(), respApdu.data(), respApdu.size());
    ALOGD("SecureElement:%s selectApdu resp_len = %d", __func__,resp_len);

    if (resp_len < 0 || static_cast<size_t>(resp_len) > respApdu.size())
    {
        ALOGE("SecureElement:%s selectApdu resp_len = %d", __func__,resp_len);
        if (deinitializeSE() != SUCCESS) {
             ALOGE("SecureElement:%s deinitializeSE Failed", __func__);
        }
        mSecureElementStatus = IOERROR;
        return ScopedAStatus::fromServiceSpecificError(mSecureElementStatus);
    }
    else
    {
        respApdu.resize(resp_len);
        sw = (respApdu.at(respApdu.size() - 2) << 8) + respApdu.at(respApdu.size() - 1);
        dump_bytes("RESP: ", respApdu.data(), respApdu.size());

        if (respApdu[respApdu.size() - 2] == 0x90 || respApdu[respApdu.size() - 2] == 0x62 || respApdu[respApdu.size() - 2] == 0x63) {
            response.insert(response.end(), respApdu.begin(), respApdu.end());

            mSecureElementStatus = SUCCESS;
        }
        else if ( respApdu[respApdu.size() - 2] == 0x61 ||  respApdu[respApdu.size() - 2] == 0x6C)
        {
            response.insert(response.end(), respApdu.begin(), respApdu.end()-2);

            getResponseOffset += (respApdu.size());
            _getResponse[4] = respApdu[respApdu.size() - 1];
            _getResponse[0] = cmdApdu[0];

            dump_bytes("getResponse CMD: ", _getResponse, 5);

            cmdApdu.clear();
            for (size_t i = 0; i < sizeof(_getResponse); i++) {
                cmdApdu.push_back(_getResponse[i]);
            }
            cmdApdu.at(0) = ext_channelNumber;

            if( respApdu[respApdu.size() - 2] == 0x6C)
            {
                cmdApdu.at(4) = respApdu[respApdu.size()  - 1];
                dump_bytes("case2 getResponse CMD: ", cmdApdu.data(), cmdApdu.size());
            }
            else
                dump_bytes("getResponse CMD: ", cmdApdu.data(), cmdApdu.size());

            goto send;
        }
        else if (sw == 0x6A80 || sw == 0x6A81)
            mSecureElementStatus = IOERROR;
        else if (sw == 0x6A82 || sw == 0x6985 || sw == 0x6999)
            mSecureElementStatus = NO_SUCH_ELEMENT_ERROR;
        else if (sw == 0x6A86 ||sw == 0x6A87)
            mSecureElementStatus = UNSUPPORTED_OPERATION;
    }

    // Check if SELECT command failed
    if (mSecureElementStatus != SUCCESS) {
        return ScopedAStatus::fromServiceSpecificError(mSecureElementStatus);
    }

    ALOGD("SecureElement:%s mSecureElementStatus = %d", __func__, (int)mSecureElementStatus);
    if(mSecureElementStatus != SUCCESS)
        return ScopedAStatus::fromServiceSpecificError(mSecureElementStatus);
    else
        return ScopedAStatus::ok();
}


// Redirect libse-thales internal logs to Android logcat.
// The string s is prefixed with LOG_ESC ("\001") + level digit (see log.h):
//   0=ERR, 1=WARN, 2=NOTICE, 3=INFO, 4=DEBUG
static void libseThalesLogCallback(struct thalesEse_ctx* /*ctx*/, const char* s)
{
    if (s == nullptr || s[0] == '\0') return;

    int level = 3; // default: INFO
    if (s[0] == '\001') {
        if (s[1] == '\0') return;           // lone ESC byte, nothing to log
        if (s[1] >= '0' && s[1] <= '4')
            level = s[1] - '0';
        s += 2;                             // skip "\001X" prefix
        if (s[0] == '\0') return;           // empty message after prefix
    }

    // Clamp oversized messages
    const size_t MAX_MSG_LEN = 512;
    const size_t len = strnlen(s, MAX_MSG_LEN + 1);
    if (len > MAX_MSG_LEN) {
        char buf[MAX_MSG_LEN + 1];
        memcpy(buf, s, MAX_MSG_LEN);
        buf[MAX_MSG_LEN] = '\0';
        switch (level) {
            case 0:  ALOG(LOG_ERROR, LOG_TAG_LIBSE, "%s [truncated]", buf); break;
            case 1:  ALOG(LOG_WARN, LOG_TAG_LIBSE, "%s [truncated]", buf); break;
            case 2:
            case 3:  ALOG(LOG_INFO, LOG_TAG_LIBSE, "%s [truncated]", buf); break;
            default: ALOG(LOG_DEBUG, LOG_TAG_LIBSE, "%s [truncated]", buf); break;
        }
        return;
    }

    switch (level) {
            case 0:  ALOG(LOG_ERROR, LOG_TAG_LIBSE, "%s", s); break;
            case 1:  ALOG(LOG_WARN, LOG_TAG_LIBSE, "%s", s); break;
            case 2:
            case 3:  ALOG(LOG_INFO, LOG_TAG_LIBSE, "%s", s); break;
            default: ALOG(LOG_DEBUG, LOG_TAG_LIBSE, "%s", s); break;
    }
}

int SecureElement::initializeSE() {
    ALOGD("SecureElement:%s -- begin", __func__);

    if (checkSeUp) {
        ALOGD("SecureElement:%s Already initialized", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return EXIT_SUCCESS;
    }

    // Intialize lock if nedeed
    if(!lockActivated_.has_value())
    {
        ALOGI("SecureElement:%s Check eSE HAL properties to activate SE Lock mechanism ...", __func__);

        std::optional<int> lock = getPropertyValue(propertySEHalLock_);
        std::optional<int> lockDuration = getPropertyValue(propertySEHalLockDuration_);
        std::optional<int> lockUID = getPropertyValue(propertySEHalLockUID_);

        if( !lock.has_value() || !lockDuration.has_value() || !lockUID.has_value() )
        {
            if( !lock.has_value() )
                ALOGI("SecureElement:%s property [%s] is undefined, empty or not an integer", __func__, propertySEHalLock_.c_str());

            if( !lockDuration.has_value() )
                ALOGI("SecureElement:%s property [%s] is undefined, empty or not an integer", __func__, propertySEHalLockDuration_.c_str());

            if( !lockUID.has_value() )
                ALOGI("SecureElement:%s Property [%s] is undefined, empty or not an integer", __func__, propertySEHalLockUID_.c_str());

            ALOGI("SecureElement:%s SE HAL lock mechanism deactivated", __func__);
            lockActivated_ = false;
        }
        else
        {

            ALOGD("SecureElement:%s property[%s]=%d", __func__, propertySEHalLock_.c_str(), lock.value());
            ALOGD("SecureElement:%s property[%s]=%d", __func__, propertySEHalLockDuration_.c_str(), lockDuration.value());
            ALOGD("SecureElement:%s Lock UID defined by property [%s]: %d", __func__, propertySEHalLockUID_.c_str(), lockUID.value());

            ALOGI("SecureElement:%s SE HAL lock mechanism activated", __func__);


            lockActivated_ = true;

            ALOGD("SecureElement:%s Automatic lock configuration ...", __func__);

            if( lockDuration.value() < defaultLockDuration_)
            {
                ALOGD("SecureElement:%s Set property[%s]=to '%d'", __func__, propertySEHalLockDuration_.c_str(), defaultLockDuration_);
                android::base::SetProperty( propertySEHalLockDuration_, std::to_string(defaultLockDuration_));
            }

            if( lock.value() != 1 )
            {
                ALOGD("SecureElement:%s Set property[%s]=to '1'", __func__, propertySEHalLock_.c_str());
                android::base::SetProperty( propertySEHalLock_, "1");
            }

            lockUID_ = lockUID;
        }
    }

    if (thalesEse_new(&ctx) < 0) {
        ALOGE("SecureElement:%s thalesEse_new FATAL:%s", __func__,strerror(errno));
        ALOGD("SecureElement:%s -- end", __func__);
        return EXIT_FAILURE;
    }

    thalesEse_set_log_fn(ctx, libseThalesLogCallback);
    thalesEse_set_log_level(ctx, 3);

    char libVersion[16];
    thalesEse_get_version( libVersion, sizeof(libVersion));
    ALOGD("SecureElement:%s Using SE-GTO version: %s", __func__, libVersion);

    openConfigFile(1);

    if (thalesEse_open(ctx) < 0) {
        ALOGE("SecureElement:%s thalesEse_open FATAL:%s", __func__,strerror(errno));
        ALOGD("SecureElement:%s -- end", __func__);
        return EXIT_FAILURE;
    }

#ifndef LEGACY
    if (cipRequest() < 0) {
#else
    if (resetSE() < 0) {
#endif // LEGACY
        thalesEse_close(ctx);
        ctx = nullptr;
        ALOGD("SecureElement:%s -- end", __func__);
        return EXIT_FAILURE;
    }

    checkSeUp = true;

    ALOGD("SecureElement:%s -- end", __func__);
    return EXIT_SUCCESS;
}

ScopedAStatus SecureElement::init(const std::shared_ptr<ISecureElementCallback>& clientCallback)
{
    ALOGD("SecureElement:%s -- begin", __func__);
    const SecureElementApiLockGuard lockApi(mutexApi_);

    if (clientCallback == nullptr)
    {
        ALOGE("SecureElement:%s clientCallback == nullptr", __func__);
        return ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }

    //////////////////////////////////
    // Register application caller

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    // Check if this exact binder is already registered (idempotent re-init)
    bool newBinder = true;
    auto incomingBinder = clientCallback->asBinder().get();
    for (const auto& existing : callers_) {
        if (existing.binder_.get() == incomingBinder) {
            ALOGD("SecureElement:%s same binder already registered for PID=%d", __func__, callerPid);
            newBinder = false;
            break;
        }
    }

    if( newBinder)
    {
        ALOGD("SecureElement:%s  Not existing binder => registering it ...", __func__ );

        // Check if caller is already registered
        auto counter = std::count_if(callers_.begin(), callers_.end(), [callerPid] (const CallerInfo& callerInfo) {
            return ( callerInfo.deathCookie_ != nullptr ? callerInfo.deathCookie_->pid_ == callerPid : 0 );} );

        if (counter > 0)
            ALOGD("SecureElement:%s PID=%d have already %d registration(s)", __func__, static_cast<int> (callerPid), static_cast<int> (counter));

        ++lastIdValue_;

        ALOGD("SecureElement:%s registering application caller with id #%u ...", __func__, lastIdValue_);

        uint32_t callerId = lastIdValue_;
        CallerInfo callerInfo;
        callerInfo.binder_         = clientCallback->asBinder();
        callerInfo.clientCallback_ = clientCallback;
        // shared_ptr ref #1; ref #2 is the heap linkCookie_ below.
        callerInfo.deathCookie_ = std::make_shared<DeathCookie>(DeathCookie{
            callerId,
            std::weak_ptr<SecureElement>(this->ref<SecureElement>()),
            callerPid,
            callerUid
        });
        callerInfo.linkCookie_  = new std::shared_ptr<DeathCookie>(callerInfo.deathCookie_);

        binder_status_t binder_status = AIBinder_linkToDeath(
            callerInfo.binder_.get(), callerDeathRecipient_.get(), callerInfo.linkCookie_);
        if (binder_status == STATUS_OK)
        {
            LOG(DEBUG) << "SecureElement:" << __func__ << " AIBinder_linkToDeath() done successfully";
            ALOGD("SecureElement:%s registering PID %d (callerId #%u)...", __func__, callerPid, callerId);
            callers_.push_back(std::move(callerInfo));
        }
        else
        {
            LOG(WARNING) << "SecureElement:" << __func__ << " AIBinder_linkToDeath() failed => no monitoring!";
            // linkToDeath failed: onCookieUnlinked() will never fire, free the heap ptr here.
            delete callerInfo.linkCookie_;
            callerInfo.linkCookie_ = nullptr;
            callerInfo.deathCookie_.reset();
        }
    }

    if(!checkSeUp)
    {
        // Not yet initialized
        if (initializeSE() != EXIT_SUCCESS) {
            ALOGE("SecureElement:%s initializeSE Failed", __func__);
            notifyAll(false, "SE Initialized failed");
        } else {
            ALOGD("SecureElement:%s initializeSE Success", __func__);
            notifyAll(true, "SE Initialized");
        }
    }
    else
    {
        // SE already up — notify only the newly registered caller, not all callers.
        ALOGD("SecureElement:%s already initialized, notifying new caller (PID=%d) only ...", __func__, callerPid);
        notify(clientCallback, true, "SE (already) Initialized");
    }

    ALOGD("SecureElement:%s -- end", __func__);
    return ScopedAStatus::ok();
}

void SecureElement::registerCaller(const std::shared_ptr<ISecureElementCallback>& clientCallback, pid_t callerPid, uid_t callerUid)
{
    ALOGD("SecureElement:%s -- begin", __func__);

    // Check if caller is already registered
    auto counter = std::count_if(callers_.begin(), callers_.end(), [callerPid] (const CallerInfo& callerInfo) {
        return ( callerInfo.deathCookie_ != nullptr ? callerInfo.deathCookie_->pid_ == callerPid : 0 );} );

    if (counter > 0)
        ALOGD("SecureElement:%s PID=%d have already %d registration(s)", __func__, callerPid, static_cast<int> (counter));

    ++lastIdValue_;

    uint32_t callerId = lastIdValue_;
    CallerInfo callerInfo;
    callerInfo.binder_         = clientCallback->asBinder();
    callerInfo.clientCallback_ = clientCallback;
    // shared_ptr ref #1; ref #2 is the heap linkCookie_ below.
    callerInfo.deathCookie_ = std::make_shared<DeathCookie>(DeathCookie{
        callerId,
        std::weak_ptr<SecureElement>(this->ref<SecureElement>()),
        callerPid,
        callerUid
    });
    callerInfo.linkCookie_  = new std::shared_ptr<DeathCookie>(callerInfo.deathCookie_);

    binder_status_t binder_status = AIBinder_linkToDeath(
        callerInfo.binder_.get(), callerDeathRecipient_.get(), callerInfo.linkCookie_);
    if (binder_status == STATUS_OK)
    {
        LOG(DEBUG) << "SecureElement:" << __func__ << " AIBinder_linkToDeath() done successfully";
        ALOGD("SecureElement:%s registering PID %d (callerId #%u)...", __func__, callerPid, callerId);
        callers_.push_back(std::move(callerInfo));
    }
    else
    {
        LOG(WARNING) << "SecureElement:" << __func__ << " AIBinder_linkToDeath() failed => no monitoring!";
        // linkToDeath failed: onCookieUnlinked() will never fire, free the heap ptr here.
        delete callerInfo.linkCookie_;
        callerInfo.linkCookie_ = nullptr;
        callerInfo.deathCookie_.reset();
    }

    ALOGD("SecureElement:%s -- end", __func__);
}

ScopedAStatus SecureElement::getAtr(std::vector<uint8_t>* aidl_return) {
    const SecureElementApiLockGuard lockApi(mutexApi_);

    // Check that initialization has been done successfully
    if (!checkSeUp) {
        ALOGW("SecureElement:%s SE not initialized or deinitialized", __func__);
    }

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    std::vector<uint8_t> response;
    if( atr_size > 0 ) {
        response.resize(atr_size);
        memcpy(&response[0], atr, atr_size);
    }
    *aidl_return = response;

    return ScopedAStatus::ok();
}

ScopedAStatus SecureElement::isCardPresent(bool* aidl_return) {
    const SecureElementApiLockGuard lockApi(mutexApi_);

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    *aidl_return = true;

    return ScopedAStatus::ok();
}

ScopedAStatus SecureElement::transmit(const std::vector<uint8_t>& data, std::vector<uint8_t>* aidl_return) {

    ALOGD("SecureElement:%s -- begin", __func__);
    const SecureElementApiLockGuard lockApi(mutexApi_);

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    if( lockActivated_.has_value() && lockActivated_.value() && isHalLocked(callerUid))
    {
        ALOGW("SecureElement:%s SE HAL access locked --> Returning IOERROR", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificErrorWithMessage(IOERROR, "eSE HAL access locked for SE Update");
    }

    int resp_len = 0;
    ScopedAStatus status = ScopedAStatus::fromServiceSpecificError(FAILED);

    uint8_t resp[MAX_APDU_SIZE] = {0};

    std::vector<uint8_t> result;

    if (checkSeUp && !channelOpened_.empty()) {
        dump_bytes("CMD: ", data.data(), data.size());
        resp_len = thalesEse_apdu_transmit(ctx, data.data(), data.size(), resp, sizeof(resp));

        if (resp_len < 0) {
            ALOGE("SecureElement:%s: transmit failed", __func__);
            if (deinitializeSE() != SUCCESS) {
                ALOGE("SecureElement:%s deinitializeSE Failed", __func__);
            }
        } else {
            dump_bytes("RESP: ", resp, resp_len);
            result.resize(resp_len);
            memcpy(&result[0], resp, resp_len);
            status = ScopedAStatus::ok();
        }
    } else {
        ALOGE("SecureElement:%s: transmit failed! No channel is open", __func__);
        status = ScopedAStatus::fromServiceSpecificError(CHANNEL_NOT_AVAILABLE);
    }

    aidl_return->assign(result.begin(), result.end());
    return status;
}

ScopedAStatus SecureElement::openLogicalChannel(const std::vector<uint8_t>& aid, int8_t p2, ::aidl::android::hardware::secure_element::LogicalChannelResponse* aidl_return) {
    ALOGD("SecureElement:%s -- begin", __func__);
    const SecureElementApiLockGuard lockApi(mutexApi_);

    std::vector<uint8_t> respApdu(MAX_APDU_SIZE);
    int resp_len = 0;
    uint8_t channelNumber = 0xff;

    int mSecureElementStatus = IOERROR;

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    if( lockActivated_.has_value() && lockActivated_.value() && isHalLocked(callerUid))
    {
        ALOGW("SecureElement:%s SE HAL access locked --> Returning IOERROR", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificErrorWithMessage(IOERROR, "eSE HAL access locked for SE Update");
    }

    if (!checkSeUp) {
        if (initializeSE() != EXIT_SUCCESS) {
            ALOGE("SecureElement:%s: Failed to re-initialise the eSE HAL", __func__);
            notifyAll(false, "SE Initialized failed");
            return ScopedAStatus::fromServiceSpecificError(IOERROR);
        }
    }

    if (aid.size() > MAX_AID_LEN) {
        ALOGE("SecureElement:%s: Bad AID size", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificError(FAILED);
    }

    dump_bytes("CMD: ", _openChannel, sizeof(_openChannel));

    resp_len = thalesEse_apdu_transmit(ctx, _openChannel, sizeof(_openChannel), respApdu.data(), respApdu.size());
    ALOGD("SecureElement:%s Manage channel resp_len = %d", __func__,resp_len);

    if (resp_len >= 2 && static_cast<size_t>(resp_len) <= respApdu.size()){
        //no overflow, OK
        respApdu.resize(resp_len);
        dump_bytes("RESP: ", respApdu.data(), respApdu.size());
    }
    else
    {
        //invalid response or overflow
        if (deinitializeSE() != SUCCESS) {
             ALOGE("SecureElement:%s deinitializeSE Failed", __func__);
        }

        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificError(IOERROR);
    }

    uint16_t sw = (respApdu.at(respApdu.size() - 2) << 8) + respApdu.at(respApdu.size() - 1);
    if (respApdu.size() == 3 && sw == 0x9000)
    {
        channelNumber = respApdu.at(0);

        ALOGD("SecureElement:%s Logical channel #%d opened", __func__, channelNumber);
        mSecureElementStatus = SUCCESS;
    }
    else
    {
        ALOGW("SecureElement:%s Unable to open a logical channel!", __func__);
        if (sw == 0x6A81 || sw == 0x6881)
            mSecureElementStatus = CHANNEL_NOT_AVAILABLE;
        else
            mSecureElementStatus = IOERROR;
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificError(mSecureElementStatus);
    }

    std::vector<uint8_t> response;
    ScopedAStatus status = SecureElement::_selectAID(aid, p2, channelNumber, response);
    if( status.isOk())
    {
        ALOGD("SecureElement:%s select AID done successfully on channel #%d", __func__, channelNumber);

        *aidl_return = LogicalChannelResponse{
            .channelNumber = static_cast<int8_t>(channelNumber),
            .selectResponse = response,
        };

        channelOpened_.insert(std::pair<int8_t, ChannelInfo>( static_cast<int8_t>(channelNumber),
            { AIBinder_getCallingPid(), AIBinder_getCallingUid(), aid} ));
    }
    else
    {
        ALOGD("SecureElement:%s Unable to select AID, closing opened channel...", __func__);
        internalCloseChannel(channelNumber, false);
    }

    ALOGD("SecureElement:%s -- end", __func__);
    return status;
}

ScopedAStatus SecureElement::openBasicChannel(const std::vector<uint8_t>& aid, int8_t p2, std::vector<uint8_t>* aidl_return) {
    ALOGD("SecureElement:%s -- begin", __func__);
    const SecureElementApiLockGuard lockApi(mutexApi_);

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    if( lockActivated_.has_value() && lockActivated_.value() && isHalLocked(callerUid))
    {
        ALOGW("SecureElement:%s SE HAL access locked --> Returning IOERROR", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificErrorWithMessage(IOERROR, "eSE HAL access locked for SE Update");
    }
   

    if (!channelOpened_.empty() && channelOpened_.find(BASIC_CHANNEL) != channelOpened_.end() ) {
        ALOGE("SecureElement:%s: Basic Channel already open", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificError(CHANNEL_NOT_AVAILABLE);
    }

    if (!checkSeUp) {
        if (initializeSE() != EXIT_SUCCESS) {
            ALOGE("SecureElement:%s: Failed to re-initialise the eSE HAL", __func__);
            notifyAll(false, "SE Initialized failed");
            ALOGD("SecureElement:%s -- end", __func__);
            return ScopedAStatus::fromServiceSpecificError(IOERROR);
        }
    }

    if (aid.size() > MAX_AID_LEN) {
        ALOGE("SecureElement:%s: Bad AID size", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificError(FAILED);
    }

    std::vector<uint8_t> response;
    ScopedAStatus status = _selectAID(aid, p2, BASIC_CHANNEL, response);
    if( status.isOk() )
    {
        // Select done successfully => basic channel opened
        ALOGD("SecureElement:%s Basic channel opened successfully", __func__);

        *aidl_return = response;

        channelOpened_.insert(std::pair<int8_t, ChannelInfo>( BASIC_CHANNEL,
            { AIBinder_getCallingPid(), AIBinder_getCallingUid(), aid} ));
    }
    else
    {
        ALOGW("SecureElement:%s Unable to open Basic channel!", __func__);
        if( channelOpened_.empty() )
        {
            ALOGD("SecureElement:%s No channel opened -> deinitialize SE...", __func__);
            if (deinitializeSE() != SUCCESS) {
                ALOGE("SecureElement:%s deinitializeSE Failed", __func__);
            }
        }
    }

    ALOGD("SecureElement:%s -- end", __func__);

    return status;
}

ScopedAStatus SecureElement::closeChannel(int8_t channelNumber) {
    ALOGD("SecureElement:%s -- begin", __func__);
    const SecureElementApiLockGuard lockApi(mutexApi_);

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    if( lockActivated_.has_value() && lockActivated_.value() && isHalLocked(callerUid))
    {
        ALOGW("SecureElement:%s SE HAL access locked --> Returning IOERROR", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificErrorWithMessage(IOERROR, "eSE HAL access locked for SE Update");
    }


    if (!checkSeUp) {
        ALOGE("SecureElement:%s cannot closeChannel, HAL is deinitialized", __func__);
        ALOGD("SecureElement:%s end", __func__);
        return ScopedAStatus::fromServiceSpecificErrorWithMessage(FAILED, "eSE HAL is deinitialized");
    }

    int closeChannelStatus = internalCloseChannel(channelNumber, true);

    ALOGD("SecureElement:%s -- end", __func__);
    if(closeChannelStatus != SUCCESS)
        return ScopedAStatus::fromServiceSpecificError(closeChannelStatus);
    else
        return ScopedAStatus::ok();
}

int SecureElement::internalCloseChannel(int8_t channelNumber, bool searchAndRemoveEntry)
{
    ALOGD("SecureElement:%s -- begin", __func__);


    int closeChannelStatus = FAILED;

    if (channelNumber < 0) {
        ALOGE("SecureElement:%s Channel not supported", __func__);
        closeChannelStatus = FAILED;
    } else if (channelNumber == 0) {
        ALOGD("SecureElement:%s Closing basic channel...", __func__);
        closeChannelStatus = SUCCESS;
    } else {
        ALOGD("SecureElement:%s Closing logical channel #%d ...", __func__, channelNumber);

        std::vector<uint8_t> cmd(_closeChannel, _closeChannel+5);
        std::vector<uint8_t> resp(10);

        cmd.at(3) = channelNumber;

        dump_bytes("CMD: ", cmd.data(), cmd.size());
        int resp_len = thalesEse_apdu_transmit(ctx, cmd.data(), cmd.size(), resp.data(), resp.size());
        if (resp_len >= 0){
            resp.resize(resp_len);
            dump_bytes("RESP: ", resp.data(), resp.size());

            if ((resp[resp_len - 2] == 0x90) && (resp[resp_len - 1] == 0x00)) {
                closeChannelStatus = SUCCESS;
                ALOGD("SecureElement:%s Logical channel #%d closed successfully", __func__, channelNumber);
            } else {
                closeChannelStatus = FAILED;
                ALOGW("SecureElement:%s Closing logical channel #%d failed", __func__, channelNumber);
            }
        }
        else if (resp_len < 0) {
            closeChannelStatus = FAILED;
            ALOGW("SecureElement:%s Closing logical channel #%d failed (unable to transmit APDU)", __func__, channelNumber);
            if (deinitializeSE() != SUCCESS) {
                ALOGE("SecureElement:%s deinitializeSE Failed", __func__);
            }
        }
    }

    if(closeChannelStatus == SUCCESS && searchAndRemoveEntry)
    {
        auto mapEntry = channelOpened_.find(channelNumber);
        if( mapEntry != channelOpened_.end())
        {
            ALOGD("SecureElement:%s Erasing channel #%d from monitoring ...", __func__, channelNumber);
            channelOpened_.erase(mapEntry);
            ALOGD("SecureElement:%s channel #%d erased from monitoring", __func__, channelNumber);
        }
        else
            ALOGW("SecureElement:%s Unable to erase channel #%d from monitoring (entry not found)!", __func__, channelNumber);
    }

    if (closeChannelStatus == SUCCESS && channelOpened_.empty()) {
        ALOGD("SecureElement:%s All Channels are closed, deinitialize SE...", __func__);
        if (deinitializeSE() != SUCCESS) {
            ALOGE("SecureElement:%s deinitializeSE Failed", __func__);
        }
    }
    ALOGD("SecureElement:%s -- end", __func__);

    return closeChannelStatus;
}

void
SecureElement::notify(const std::shared_ptr<ISecureElementCallback>& callback, bool state, const char *message)
{
    ALOGD("SecureElement:%s -- begin", __func__);
    ALOGD("SecureElement:%s state:'%s', message:'%s'", __func__, (state ? "True":"False"), message);

    if (callback == nullptr) {
        ALOGW("SecureElement:%s callback is null, no notification sent", __func__);
        return;
    }

    std::thread([callback, state, message]() {
        ALOGD("SecureElement: Notification thread started");
        const NotificationThreadLockGuard lockNotification(mutexNotifyThread_);
        ALOGD("SecureElement: Calling onStateChange(%s,'%s') ...", (state ? "True":"False"), message);
        callback->onStateChange(state, message);
        ALOGD("SecureElement: onStateChange() terminated");
        ALOGD("SecureElement: Notification thread terminated");
    }).detach();

    ALOGD("SecureElement:%s -- end", __func__);
}

void
SecureElement::notifyAll(bool state, const char *message)
{
    ALOGD("SecureElement:%s -- begin", __func__);

    ALOGD("SecureElement:%s state:'%s', message:'%s'", __func__, (state ? "True":"False"), message);

//    if (lastSecureElementStatusSend_.has_value() && lastSecureElementStatusSend_.value() == state) {
//        ALOGD("SecureElement:%s state unchanged -> skip", __func__);
//        return;
//    }

    // Snapshot of the most recent valid callback per PID.
    // Built under mutexApi_ so it can be safely passed to the notification thread.
    std::vector<std::shared_ptr<ISecureElementCallback>> callbacks;
    // Tracks PIDs already added to callbacks to avoid duplicate notifications.
    std::set<pid_t> seenPids;

    for (auto it = callers_.rbegin(); it != callers_.rend(); ++it) {
        if (it->deathCookie_ == nullptr)
            continue;

        pid_t pid = it->deathCookie_->pid_;

        // A process may call init() multiple times (e.g. reconnection).
        // Iterating in reverse ensures the first entry seen for a given PID
        // is the most recently registered one. Older entries are skipped.
        if (seenPids.count(pid) > 0)
            continue;
        seenPids.insert(pid);

        // AIBinder_isAlive() is racy by nature: if it returns false, cleanup is triggered;
        // if true but the process dies right after, onStateChange() returns a transport error
        // (silently ignored) and onCallerDied() will fire to complete the cleanup.
        AIBinder* binder = it->binder_.get();
        if (binder == nullptr || !AIBinder_isAlive(binder)) {
            ALOGW("SecureElement:%s binder PID=%d dead, triggering cleanup", __func__, pid);

            const uint32_t callerId = it->deathCookie_->callerId_;
            const uid_t    uid      = it->deathCookie_->uid_;
            // Capture weak_ptr instead of raw this — prevents UAF if SecureElement is destroyed
            // before the cleanup thread acquires mutexApi_.
            const std::weak_ptr<SecureElement> weakSelf = this->ref<SecureElement>();

            std::thread([weakSelf, callerId, pid, uid]() {
                const SecureElementApiLockGuard lockApi(mutexApi_);
                auto self = weakSelf.lock();
                if (self != nullptr)
                    self->cleanupCaller(callerId, pid, uid);
            }).detach();

            continue;
        }

        if (it->clientCallback_ != nullptr)
            callbacks.push_back(it->clientCallback_);
    }

    if (callbacks.empty()) {
        ALOGD("SecureElement:%s No valid callback registered, no notification sent", __func__);
        return;
    }

    ALOGD("SecureElement:%s Sending notification to %zu process(es)", __func__, callbacks.size());

    std::thread([callbacks, state, message]() {
        ALOGD("SecureElement: Notification thread started");
        const NotificationThreadLockGuard lockNotification(mutexNotifyThread_);
        for (const auto& cb : callbacks) {
            ALOGD("SecureElement: Calling onStateChange(%s,'%s') ...", (state ? "True":"False"), message);
            cb->onStateChange(state, message);
            ALOGD("SecureElement: onStateChange() terminated");
        }
        ALOGD("SecureElement: Notification thread terminated");
    }).detach();

    lastSecureElementStatusSend_ = state;

    ALOGD("SecureElement:%s -- end", __func__);
}

void
SecureElement::dump_bytes(const char* message, const uint8_t *bytes, int size)
{
    if (!debug_log_enabled) return;

    if (bytes == nullptr || size <= 0) return;

    std::string result;
    result.reserve(size * 3 + strlen(message));

    result += message;
    result += " :";
    char buffer[4];
    for (int i = 0; i < size; ++i) {
        snprintf(buffer, sizeof(buffer), "%02X%s", bytes[i], (i < size - 1) ? ":" : "");
        result += buffer;
    }

    ALOGD("SecureElement:%s ==> size = %d data = %s", __func__, size, result.c_str());
}

int
SecureElement::toint(char c)
{
    if ((c >= '0') && (c <= '9'))
        return c - '0';

    if ((c >= 'A') && (c <= 'F'))
        return c - 'A' + 10;

    if ((c >= 'a') && (c <= 'f'))
        return c - 'a' + 10;

    return 0;
}

int
SecureElement::run_apdu(struct thalesEse_ctx *ctx, const uint8_t *apdu, uint8_t *resp, int n, int verbose)
{
    if (verbose)
        dump_bytes("APDU: ", apdu, n);


    n = thalesEse_apdu_transmit(ctx, apdu, n, resp, sizeof(resp));
    if (n < 0) {
        ALOGE("SecureElement:%s FAILED: APDU transmit (%s).\n\n", __func__, strerror(errno));
        return -2;
    } else if (n < 2) {
        dump_bytes("RESP: ", resp, n);
        ALOGE("SecureElement:%s FAILED: not enough data to have a status word.\n", __func__);
        return -2;
    }

    if (verbose) {
        int sw = (resp[n - 2] << 8) | resp[n - 1];
        printf("%d bytes, SW=0x%04x\n", n - 2, sw);
        if (n > 2)
            dump_bytes("RESP: ", resp, n - 2);
    }
    return 0;
}

// Helper function: trim whitespace from both ends
static std::string trim(const std::string& str) {
    auto start = std::find_if_not(str.begin(), str.end(),
                                   [](unsigned char c) { return std::isspace(c); });
    auto end = std::find_if_not(str.rbegin(), str.rend(),
                                 [](unsigned char c) { return std::isspace(c); }).base();
    return (start < end) ? std::string(start, end) : std::string();
}

// Helper function: split key=value, handling multiple separators
static bool splitKeyValue(const std::string& line, std::string& key, std::string& value) {
    // Find first separator (space, =, or ;)
    auto sep_pos = line.find_first_of(" =;");
    if (sep_pos == std::string::npos) {
        return false;
    }

    key = trim(line.substr(0, sep_pos));

    // Find start of value (skip all separators)
    auto value_start = line.find_first_not_of(" =;", sep_pos);
    if (value_start == std::string::npos) {
        return false;
    }

    // Find end of value (before trailing separators)
    auto value_end = line.find_last_not_of(" =;\r\n");
    value = line.substr(value_start, value_end - value_start + 1);

    return !key.empty() && !value.empty();
}

int
SecureElement::parseConfigFile(FILE *f, int verbose)
{
    char buffer[1024];
    int line_num = 0;

    while (fgets(buffer, sizeof(buffer), f) != nullptr) {
        line_num++;

        std::string line(buffer);
        line = trim(line);

        // Skip empty lines and comments
        if (line.empty() || line[0] == '#') {
            continue;
        }

        std::string key, value;
        if (!splitKeyValue(line, key, value)) {
            ALOGW("SecureElement:%s Line %d: Invalid format", __func__, line_num);
            continue;
        }

        // Process configuration keys
        if (key == CONFIG_KEY_DEVICE_NODE) {
            ALOGD("SecureElement:%s Defined node: %s", __func__, value.c_str());

            if (value.length() > 0 && value.length() < 256) {
                thalesEse_set_devnode(ctx, value.c_str());
            } else {
                ALOGE("SecureElement:%s Line %d: Invalid DEV_NODE value length: %zu",
                      __func__, line_num, value.length());
            }

        } else if (key == CONFIG_KEY_DEBUG) {
            ALOGD("SecureElement:%s Log state: %s", __func__, value.c_str());

            if (value == "enable") {
                debug_log_enabled = true;
                thalesEse_set_log_level(ctx, 4);
            } else if (value == "disable") {
                debug_log_enabled = false;
                thalesEse_set_log_level(ctx, 3);
            } else {
                ALOGW("SecureElement:%s Line %d: Unknown DEBUG_MODE value '%s'",
                      __func__, line_num, value.c_str());
            }

        } else if (key == CONFIG_KEY_FREQUENCY) {
            size_t pos = 0;
            int result = std::stoi(value, &pos);

            if (pos == value.length()) {
                ALOGD("SecureElement:%s Frequency: %s", __func__, value.c_str());
                thalesEse_set_frequency(ctx, result);
            } else {
                ALOGW("SecureElement:%s Line %d: Unknown FREQUENCY value '%s'",
                      __func__, line_num, value.c_str());
            }

        } else {
            ALOGW("SecureElement:%s Line %d: Unknown key '%s'",
                  __func__, line_num, key.c_str());
        }
    }

    if (ferror(f)) {
        ALOGE("SecureElement:%s Error reading config file", __func__);
        return -1;
    }

    return 0;
}


int SecureElement::openConfigFile(int verbose)
{
    int   r =-1;

    /* filename is not NULL */
    ALOGD("SecureElement:%s Open Config file : %s", __func__, config_filename.c_str());
    FILE* f = fopen(config_filename.c_str(), "r");
    if (f) {
        r = parseConfigFile(f, verbose);
        if (r == -1) {
            perror(config_filename.c_str());
            ALOGE("SecureElement:%s Error parse %s Failed", __func__, config_filename.c_str());
        }
        if (fclose(f) != 0) {
            r = -1;
            ALOGE("SecureElement:%s Error close %s Failed", __func__, config_filename.c_str());
        }
    } else {
        ALOGE("SecureElement:%s Error open %s Failed", __func__, config_filename.c_str());
    }
    return r;
}

int SecureElement::deinitializeSE() {
    int mSecureElementStatus = FAILED;

    ALOGD("SecureElement:%s start", __func__);

    if(checkSeUp){
        if (thalesEse_close(ctx) < 0) {
            mSecureElementStatus = FAILED;
            notifyAll(false, "SE Initialized failed");
        } else {
            ctx = nullptr;
            mSecureElementStatus = SUCCESS;
            channelOpened_.clear();
        }
        checkSeUp = false;
    }else{
        ALOGD("SecureElement:%s No need to deinitialize SE", __func__);
        mSecureElementStatus = SUCCESS;
    }

    ALOGD("SecureElement:%s end", __func__);
    return mSecureElementStatus;
}

ScopedAStatus SecureElement::reset() {

    ALOGD("SecureElement:%s -- begin", __func__);
    const SecureElementApiLockGuard lockApi(mutexApi_);

    pid_t callerPid = AIBinder_getCallingPid();
    uid_t callerUid = AIBinder_getCallingUid();
    ALOGD("SecureElement:%s Caller: PID=%d, UID=%d", __func__, callerPid, callerUid);

    if( lockActivated_.has_value() && lockActivated_.value() && isHalLocked(callerUid))
    {
        ALOGW("SecureElement:%s SE HAL access locked --> Returning IOERROR", __func__);
        ALOGD("SecureElement:%s -- end", __func__);
        return ScopedAStatus::fromServiceSpecificErrorWithMessage(IOERROR, "eSE HAL access locked for SE Update");
    }


    int status = FAILED;

    if (deinitializeSE() != SUCCESS) {
        ALOGE("SecureElement:%s deinitializeSE Failed", __func__);
    }
    notifyAll(false, "reset the SE");

    if (initializeSE() == EXIT_SUCCESS) {
        notifyAll(true, "SE Initialized");
        status = SUCCESS;
    }

    ALOGD("SecureElement:%s --end", __func__);

    if(status != SUCCESS)
        return ScopedAStatus::fromServiceSpecificError(status);
    else
        return ScopedAStatus::ok();
}

std::optional<int> SecureElement::getPropertyValue(const std::string& propertyName)
{
    std::optional<int> propertyValue;

    std::string propertyValueAsString = android::base::GetProperty(propertyName, "");
    if( propertyValueAsString.empty())
    {
        ALOGV("SecureElement:%s property[%s] is empty", __func__, propertyName.c_str());
    }
    else
    {
        ALOGV("SecureElement:%s property[%s]=%s", __func__, propertyName.c_str(), propertyValueAsString.c_str());
        int intValue = 0;
        if( android::base::ParseInt(propertyValueAsString, &intValue, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()))
            propertyValue = intValue;
        else
            ALOGW("SecureElement:%s property[%s] with '%s' value is not an integer value", __func__, propertyName.c_str(), propertyValueAsString.c_str());
    }

    return propertyValue;
}

std::string SecureElement::convertHexaToString(const std::vector<uint8_t>& vector)
{
	std::string text;

	char buff[4];
	for (uint8_t byteValue : vector)
	{
		std::snprintf(buff, sizeof(buff), "%02X", byteValue);
		text.append(buff);
	}

	return text;
}

}
