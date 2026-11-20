#include "hash_utils.h"
#include "journal_storage.h"
#include "journal_template.h"
#include "outline_model.h"
#include "process_utils.h"
#include "settings.h"

#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

static int fail(const std::string &msg) {
    std::cerr << msg << "\n";
    return 1;
}

static bool exists(const std::string &path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

static int test_journal_storage() {
    char templ[] = "/tmp/pjournal-test-XXXXXX";
    char *home = mkdtemp(templ);
    if(!home) return fail("mkdtemp failed");
    std::string root = home;
    std::string journal = root + "/journal";
    setenv("HOME", root.c_str(), 1);
    g_settings.begin();
    g_settings.set("journal_dir", journal);
    g_settings.set("version_history", "1");
    if(!g_journal.begin()) return fail("journal begin failed");

    if(!g_journal.save_entry_raw("entry.md", "first", false)) return fail("save entry failed");
    if(g_journal.read_entry("entry.md") != "first") return fail("read entry mismatch");
    if(g_journal.save_entry_raw("../escape.md", "bad", false)) return fail("unsafe save accepted");
    if(exists(root + "/escape.md")) return fail("unsafe save escaped journal dir");

    FILE *f = fopen((journal + "/plain.json").c_str(), "w");
    if(!f) return fail("create json fixture failed");
    fputs("{}", f);
    fclose(f);
    if(!g_journal.read_entry("plain.json").empty()) return fail("non-journal read accepted");
    if(g_journal.delete_entry("plain.json")) return fail("non-journal delete accepted");
    if(!exists(journal + "/plain.json")) return fail("non-journal file was deleted");

    if(!g_journal.save_entry_raw("entry.md", "second", true)) return fail("save entry history failed");
    auto versions = g_journal.list_history_versions("entry.md");
    if(versions.empty()) return fail("history version missing");
    if(g_journal.read_history_version("entry.md", versions.front().filename) != "first") return fail("history content mismatch");

    if(!g_journal.save_entry_raw("empty.md", "", false)) return fail("save empty entry failed");
    if(!g_journal.save_entry_raw("empty.md", "nonempty", true)) return fail("save empty history failed");
    auto empty_versions = g_journal.list_history_versions("empty.md");
    if(empty_versions.empty()) return fail("empty history missing");
    if(!g_journal.restore_history_version("empty.md", empty_versions.front().filename)) return fail("restore empty history failed");
    if(!g_journal.read_entry("empty.md").empty()) return fail("empty history restore content mismatch");

    // 全文搜索:ASCII 大小写不敏感,中文按字节匹配,匹配可跨 4KB 读块边界
    uint32_t rev0 = g_journal.content_revision();
    if(!g_journal.save_entry_raw("search.txt", "Alpha 中文Beta", false)) return fail("save search entry failed");
    if(!g_journal.search_entry_content("search.txt", "alpha")) return fail("search lowercase miss");
    if(!g_journal.search_entry_content("search.txt", "中文beta")) return fail("search utf8 miss");
    if(g_journal.search_entry_content("search.txt", "gamma")) return fail("search false positive");
    std::string straddle(4094, 'x');
    straddle += "Needle";
    if(!g_journal.save_entry_raw("straddle.txt", straddle, false)) return fail("save straddle entry failed");
    if(!g_journal.search_entry_content("straddle.txt", "needle")) return fail("search across block boundary miss");
    if(g_journal.content_revision() == rev0) return fail("content revision not bumped on save");
    uint32_t rev1 = g_journal.content_revision();
    if(!g_journal.delete_entry("search.txt")) return fail("delete search entry failed");
    if(g_journal.content_revision() == rev1) return fail("content revision not bumped on delete");
    return 0;
}

static JsonValue ol_node(int level, const std::string &title) {
    JsonValue n = JsonValue::object();
    n.set("level", level);
    n.set("title", title);
    return n;
}

// 把整棵树压成一行 level 数字,方便和期望值直接比。
static std::string ol_levels(const JsonValue &nodes) {
    std::string s;
    for(int i = 0; i < (int)nodes.size(); ++i) s += std::to_string(nodes[i]["level"].asInt(0));
    return s;
}

static int test_outline_shift_subtree() {
    // A ─ B ─ C ─ C1 ─ D(C1 是 C 的子节点)
    JsonValue nodes = JsonValue::array();
    nodes.pushBack(ol_node(0, "A"));
    nodes.pushBack(ol_node(1, "B"));
    nodes.pushBack(ol_node(1, "C"));
    nodes.pushBack(ol_node(2, "C1"));
    nodes.pushBack(ol_node(0, "D"));
    if(ol_levels(nodes) != "01120") return fail("outline fixture levels wrong");

    // B 是 A 的第一个孩子,前面没有同层兄弟 → 降不了
    if(outline_shift_subtree(nodes, 1, +1)) return fail("demote accepted with no previous sibling");
    if(ol_levels(nodes) != "01120") return fail("rejected demote still changed levels");

    // C 的上一同层兄弟是 B → C 连同子节点 C1 一起降
    if(!outline_shift_subtree(nodes, 2, +1)) return fail("demote C rejected");
    if(ol_levels(nodes) != "01230") return fail("subtree did not follow demote: " + ol_levels(nodes));

    if(!outline_shift_subtree(nodes, 2, -1)) return fail("promote C rejected");
    if(ol_levels(nodes) != "01120") return fail("subtree did not follow promote: " + ol_levels(nodes));

    if(outline_shift_subtree(nodes, 0, -1)) return fail("promote accepted at top level");
    if(ol_levels(nodes) != "01120") return fail("rejected promote still changed levels");

    // D 得越过 C1(2)、C(1)、B(1)才找到同层的 A —— 找的是上一同层兄弟,不是上一行
    if(!outline_shift_subtree(nodes, 4, +1)) return fail("demote D rejected");
    if(ol_levels(nodes) != "01121") return fail("demote D landed under the wrong node: " + ol_levels(nodes));
    return 0;
}

static int test_journal_template() {
    // {{date}} / {{weekday}} 展开,含带空格的写法
    tm t {};
    t.tm_year = 2026 - 1900;
    t.tm_mon = 10;  // 11 月
    t.tm_mday = 17;
    t.tm_hour = 12;
    t.tm_isdst = -1;
    time_t now = mktime(&t);
    std::string out = journal_template_expand(
        "# {{date}} {{ weekday }}\n{{ date }} {{weekday}}", now);
    if(out != "# 2026-11-17 星期二\n2026-11-17 星期二") return fail("template expand mismatch: " + out);
    if(journal_template_expand("没有占位符", now) != "没有占位符") return fail("template expand touched plain text");

    if(journal_template_display_name("晨间日记.md") != "晨间日记") return fail("template display name .md");
    if(journal_template_display_name("foo.markdown") != "foo") return fail("template display name .markdown");
    if(journal_template_display_name("plain") != "plain") return fail("template display name plain");

    // 目录不存在时播种内置模板;目录已存在则不再补写
    char templ[] = "/tmp/pjournal-tpl-XXXXXX";
    char *home = mkdtemp(templ);
    if(!home) return fail("template mkdtemp failed");
    std::string root = home;
    setenv("HOME", root.c_str(), 1);
    std::string dir = root + "/Templates";
    if(exists(dir)) return fail("template dir unexpectedly exists");
    journal_template_ensure_defaults();
    auto list = journal_template_list();
    if(list.size() != 6) return fail("template seed count mismatch: " + std::to_string(list.size()));
    std::string content;
    if(!journal_template_load(list.front(), content)) return fail("seeded template not loadable");
    if(content.empty()) return fail("seeded template empty");
    if(unlink((dir + "/" + list.front()).c_str()) != 0) return fail("template unlink failed");
    journal_template_ensure_defaults();
    if(journal_template_list().size() != 5) return fail("template reseeded an existing dir");
    return 0;
}

int main() {
    if(hash::md5_hex("") != "d41d8cd98f00b204e9800998ecf8427e") return fail("md5 empty mismatch");
    if(hash::md5_hex("abc") != "900150983cd24fb0d6963f7d28e17f72") return fail("md5 abc mismatch");
    if(hash::md5_hex("message digest") != "f96b697d7cb7938d525a2f31aaf161d0") return fail("md5 phrase mismatch");

    if(!process::command_exists("sh")) return fail("expected sh in PATH");
    if(process::command_exists("pjournal-command-that-should-not-exist")) return fail("unexpected command exists");

    const char *printf_path = access("/usr/bin/printf", X_OK) == 0 ? "/usr/bin/printf" : "/bin/printf";
    if(access(printf_path, X_OK) != 0) return fail("printf not found");
    if(process::run_capture({printf_path, "hello"}) != "hello") return fail("run_capture printf mismatch");
    if(int rc = test_journal_storage()) return rc;
    if(int rc = test_journal_template()) return rc;
    if(int rc = test_outline_shift_subtree()) return rc;
    return 0;
}
