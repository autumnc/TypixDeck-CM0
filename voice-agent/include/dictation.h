#pragma once

namespace va {

// 听写服务:app 在输入框里长按空格时连过来,这边开麦录、松手后送百度识别、把文字推回去。
//
// 搬进来的理由有两个。一是这段活(ALSA 录音 + curl 子进程)以前在**每个 app 进程里**
// 各跑一份,正是「日记用完语音回到主界面卡死」的现场里那串操作;现在全机器只有这一份,
// 而且是在一个本来就不画界面的进程里跑。二是百度 Key 从此只有一处读(config/ 下那两
// 个文件),不必再让每个 app 都去读自己的 settings。
//
// 纯 POSIX 单线程 accept + 每连接一条线程,不碰 glib(daemon 里那份 glib 早就没了)。
// socket 在 ~/.typix-voice/sock,目录 0755 + socket 0600 + SO_PEERCRED 核 uid。
//
// 返回 false 表示监听没建起来(路径拿不到 / 已经有一个在跑 / bind 失败)。建不起来不是
// 致命错:app 那边连不上就退化成「没有听写」,daemon 自己照常跑小智。
bool dictation_start_server();

// 关监听并打断所有在跑的会话(进程退出时调)。
void dictation_stop_server();

}  // namespace va
