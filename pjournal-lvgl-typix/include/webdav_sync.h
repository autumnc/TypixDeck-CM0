#pragma once

#include <string>

struct WebdavSyncResult {
    bool success = false;
    std::string message;
};

WebdavSyncResult webdav_sync_journal();

// 远端根(URL + 远程目录,未编码),给界面显示用
std::string webdav_remote_base();
