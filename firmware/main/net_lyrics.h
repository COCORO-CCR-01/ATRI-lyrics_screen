#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 启动内网歌词接收任务：UDP 8618 发现上位机 -> TCP 8617 收歌词 */
void net_lyrics_start(void);
bool net_lyrics_send(const char *json);

#ifdef __cplusplus
}
#endif
