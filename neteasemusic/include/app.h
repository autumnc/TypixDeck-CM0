#pragma once

#include <lvgl.h>

#include <cstdint>
#include <functional>
#include <string>

// 主线程闭包队列。阻塞的活(weapi 请求、下载、封面)在工作线程上做完,把
// 「结果怎么落到状态里」这段捕获成闭包投回来,只有主线程会碰 LVGL 对象。
void app_post(std::function<void()> fn);

// 主菜单项。顺序就是下标,handle_menu_key 和菜单视图都按这个顺序分派。
extern const char *const kMenuItems[];
extern const int kMenuCount;

void app_create();
void app_tick();
bool app_should_quit();

// 后台播放交接(启动器设置页的「音乐后台播放」开关打开时生效)。
// app_background_prepare 在退出前问「要不要交接、交接点在哪」;
// app_background_launch 必须在 player::stop() 之后调用 —— 先把 ALSA 放开,
// 后台进程才打得开。
bool app_background_prepare(int &index, int &position_ms);
void app_background_launch(int index, int position_ms);
// --bg-play 模式主体。跑在 LVGL 初始化之前,不碰界面层。
int app_run_background(int index, int start_ms);

void app_tap(int x, int y, lv_obj_t *obj);
// 触摸点到列表第 index 行。渲染层每帧记一份命中表,点中就按这个下标回流到当前视图
// 的 OK 处理 —— 跟键盘选中那一行再按 OK 完全同一条路。
void app_tap_row(int index);

// 触摸滑动。只认上下:LV_DIR_TOP 是手指往上划(拉出歌曲信息),LV_DIR_BOTTOM 收起。
// 方向由 LVGL 的 pointer indev 手势识别给出,和 CLICKED 一样挂在 indev 上收。
void app_swipe(lv_dir_t dir);

// 输入线程经 lv_async_call 走到这里,按 C 链接导出,不受名字修饰影响。
extern "C" void app_handle_key(int key);

// 应用自己造一个键(触摸点候选、点菜单项)。和真实按键走同一条路由:
// 输入法先挑,没吃掉才轮到应用热键。
void app_key(int key);

// 当前时间(单调毫秒)。倒计时/浮层的过期判断都用它。
uint32_t app_now_ms();

// 让下一轮 app_tick() 重画。状态改完调一下即可,重复调是廉价的。
void app_invalidate();

// 底部提示条上的一句话。所有「有事发生」都从这里说,别再直接写 g_state.notice ——
// 走这里才自带退场时间:亮一会儿就收回去,底下那排按键提示(以及首页的 M菜单/搜索
// /i信息...)才回得来。
//
// 跟 app_notice 相对的是 app_progress:那种「正在做 X」的句子不能中途自己消失,
// 不然慢请求看着就像按了没反应。
void app_notice(const std::string &text);

// 提示条上的一句「正在进行」。一直挂着,直到这次操作自己给出结果 —— 成功的那条
// 路会 app_notice("") 或换句别的话,失败的那条路会 app_notice(原因)。用法见
// 「读取歌单...」那几处。
void app_progress(const std::string &text);
