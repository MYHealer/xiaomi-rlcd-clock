// 小应用网络音频播放桩：当前 RLCD 版本小应用只做屏显+按键，不接管播放器。
#include "miniapp_audio.h"

extern "C" {

bool miniapp_audio_play(const char *url)
{
    (void)url;
    return false;
}

void miniapp_audio_pause(bool paused)
{
    (void)paused;
}

void miniapp_audio_stop(void)
{
}

void miniapp_audio_poll(void)
{
}

void miniapp_audio_release(void)
{
}

const char *miniapp_audio_state(void)
{
    return "idle";
}

} // extern "C"
