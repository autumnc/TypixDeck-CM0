#pragma once

#include <string>
#include <vector>

#include "cities.h"
#include "config.h"
#include "model.h"

// 应用状态。取数在后台线程里跑,界面在主线程读 —— 两边只通过 app_view() 这一份
// 快照交换数据,谁都不直接碰下面这几个结构。
enum class LoadState { Idle, Loading, Done, Failed };

// 城市搜索浮层的状态。查询串和结果由后台的 GeoAPI 线程回填,所以对外也要拷着给。
struct SearchState {
    bool open = false;
    std::string query;
    std::vector<City> results;   // 内置匹配 + GeoAPI 结果
    int sel = 0;
    std::string msg;             // 「正在联网搜索…」/ 失败原因 / 「已经在列表里了」
    bool busy = false;           // 联网查询还在跑
};

// 一次取全:界面每帧开头调一次,拿到手的就都是自洽的副本了。
struct AppView {
    std::vector<City> cities;
    int city_index = 0;
    LoadState load = LoadState::Idle;
    std::string last_error;
    CityWeather cur;             // 当前城市的缓存(has_cur 为 false 时是空的)
    bool has_cur = false;
    SearchState search;
};

struct AppState {
    WeatherConfig cfg;           // 只在 app_start 里写,之后只读
    std::vector<City> cities;
    int city_index = 0;
    LoadState load = LoadState::Idle;
    std::string last_error;

    // 每个城市一份缓存,切城市不用重取(切回来先显示旧的,后台再刷)。
    std::vector<CityWeather> data;

    SearchState search;
};

extern AppState g_app;

// 启动:加载配置和城市、发起第一次取数。
void app_start();

// 主循环每圈调:负责到点自动刷新。
void app_tick();

unsigned long long app_now_ms();
unsigned long long app_revision();   // 后台改完状态就自增,界面靠它判断要不要重画

// 当前全部界面状态的一份副本(在锁里拷)。
AppView app_view();

// 触发一次取数(force=false 时按 refresh_minutes 节流)。
void app_refresh(bool force);

// 城市管理
void app_switch_city(int delta);
bool app_add_city(const City &c);
// 按名字删掉一个城市。只剩一个时删不掉,返回 false。
bool app_remove_city(const std::string &name);

// 搜索浮层
void app_search_open();
void app_search_close();
void app_search_input(int ch);
void app_search_backspace();
void app_search_move(int delta);
void app_search_select(int row);   // 触摸直接点到某一行
void app_search_commit();          // 选中的城市:没加过就加,加过了就删
void app_search_run_geo();         // 敲回车时发一次 GeoAPI 查询
