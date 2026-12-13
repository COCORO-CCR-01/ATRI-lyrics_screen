#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 解析一行上位机 JSON（lyric/clear/ping/hello）并更新 LVGL 歌词 */
void lyrics_feed_json(const char *line);

#ifdef __cplusplus
}
#endif
