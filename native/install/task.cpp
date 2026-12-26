#include "task.h"
#include "split_image.h"
#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace jy {
namespace {

[[noreturn]] void reject(const std::string& why) { throw std::runtime_error("任务文件无效：" + why); }

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

bool all_of(const std::string& s, int (*pred)(int)) {
    if (s.empty()) return false;
    for (unsigned char c : s) if (!pred(c)) return false;
    return true;
}

// 64 hex digits, returned in lower case.
std::string digest(const std::string& key, std::string value) {
    if (value.size() != 64 || !all_of(value, [](int c) { return std::isxdigit(c); })) reject(key + " 必须是 64 位十六进制数");
    for (auto& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

int is_id_char(int c) { return std::isalnum(c) || c == '-' || c == '_'; }

unsigned long long number(const std::string& key, const std::string& value) {
    if (!all_of(value, [](int c) { return std::isdigit(c); }) || value.size() > 19) reject(key + " 必须是正整数");
    const auto n = std::stoull(value);
    if (n == 0) reject(key + " 必须大于 0");
    return n;
}

void check_token(const std::string& key, const std::string& value) {
    if (value.rfind("JY1/GPT/", 0) != 0 && value.rfind("JY1/MBR/", 0) != 0) reject(key + " 不是 JY1 分区标识");
    // Token must end with /offset/length.
    const auto last = value.rfind('/');
    const auto prev = last == std::string::npos ? std::string::npos : value.rfind('/', last - 1);
    if (prev == std::string::npos || !all_of(value.substr(last + 1), [](int c) { return std::isdigit(c); }) ||
        !all_of(value.substr(prev + 1, last - prev - 1), [](int c) { return std::isdigit(c); }))
        reject(key + " 缺少分区偏移和长度");
}

void check_disk_token(const std::string& key, const std::string& value) {
    std::vector<std::string> part{""};
    for (const char c : value) if (c == '/') part.emplace_back(); else part.back() += c;
    if (part.size() != 6 || part[0] != "JYD1" || (part[1] != "GPT" && part[1] != "MBR" && part[1] != "RAW") || part[2].empty() ||
        !all_of(part[3], [](int c) { return std::isdigit(c); }) || part[4].empty() || part[5].empty())
        reject(key + " 不是 JYD1 硬盘标识");
}

// The name ends up as a quoted bcdedit argument: no quotes, no control characters,
// no ';' (comment marker in this format), and well-formed UTF-8.
bool valid_menu_text(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7F || c == '"' || c == ';') return false;
        const int extra = c < 0x80 ? 0 : (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xE ? 2 : (c >> 3) == 0x1E ? 3 : -1;
        if (extra < 0 || i + extra >= s.size()) return false;
        for (int k = 1; k <= extra; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += extra + 1;
    }
    return !s.empty();
}

// Language tag such as zh-CN, en-US, zh-Hant-TW: 2-3 letters, then up to two "-" parts of 2-8 letters/digits.
bool valid_locale(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i]))) ++i;
    if (i < 2 || i > 3) return false;
    for (int parts = 0; i < s.size(); ++parts) {
        if (parts == 2 || s[i] != '-') return false;
        const size_t start = ++i;
        while (i < s.size() && std::isalnum(static_cast<unsigned char>(s[i]))) ++i;
        if (i - start < 2 || i - start > 8) return false;
    }
    return true;
}

}  // namespace

Task parse_task(const std::string& raw) {
    std::string text = raw;
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
    const auto first = trim(text.substr(0, text.find('\n')));
    if (!first.empty() && first[0] == '{')
        reject("这是 JSON 模拟报告。模拟报告只供查看，不能用于部署");
    if (first != "JY-PE-TASK 1") reject("第一行必须是 JY-PE-TASK 1");

    std::map<std::string, std::set<std::string>> allowed{
        {"task", {"id", "mode", "firmware", "confirm_code", "bypass_win11_checks", "boot_menu", "copy_drivers"}},
        {"image", {"partition", "medium", "path", "index", "architecture", "size", "sha256"}},
        {"target", {"partition", "label", "required_bytes", "boot_name", "boot_locale", "clear", "allow_encrypted", "carve_from", "carve_bytes", "disk", "local_disks"}},
        {"boot", {"partition"}},
        {"keep", {"partition"}},
    };
    for (unsigned n = 2; n <= kMaxImageParts; ++n) allowed["image"].insert("part" + std::to_string(n));
    std::map<std::string, std::string> values;   // "section.key" -> value
    std::set<std::string> sections;
    std::string section;
    std::istringstream lines(text);
    std::string line;
    std::getline(lines, line);   // header
    int number_of_line = 1;
    while (std::getline(lines, line)) {
        ++number_of_line;
        const auto where = " (第 " + std::to_string(number_of_line) + " 行)";
        auto comment = line.find(" ;");
        if (comment == std::string::npos) comment = line.find("\t;");
        if (comment != std::string::npos) line.erase(comment);
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[') {
            if (line.back() != ']') reject("节名格式错误" + where);
            section = line.substr(1, line.size() - 2);
            if (!allowed.count(section)) reject("未知的节 [" + section + "]" + where);
            if (!sections.insert(section).second) reject("重复的节 [" + section + "]" + where);
            continue;
        }
        const auto eq = line.find('=');
        if (section.empty() || eq == std::string::npos) reject("无法识别的内容" + where);
        const auto key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        if (!allowed.at(section).count(key)) reject("[" + section + "] 中未知的键 " + key + where);
        if (value.empty()) reject(section + "." + key + " 为空" + where);
        if (!values.emplace(section + "." + key, value).second) reject("重复的键 " + section + "." + key + where);
    }

    auto get = [&](const std::string& k) -> std::string {
        const auto it = values.find(k);
        if (it == values.end()) reject("缺少 " + k);
        return it->second;
    };

    Task t;
    t.id = get("task.id");
    if (t.id.size() > 64 || !all_of(t.id, is_id_char)) reject("task.id 只能包含字母、数字、- 和 _");
    t.mode = get("task.mode");
    if (t.mode != "replace" && t.mode != "dual" && t.mode != "portable") reject("task.mode 必须是 replace、dual 或 portable");
    const bool portable = t.mode == "portable";
    t.firmware = get("task.firmware");
    if (t.firmware != "uefi" && t.firmware != "bios") reject("task.firmware 必须是 uefi 或 bios");
    if (portable && t.firmware != "uefi") reject("portable 模式只支持 uefi");
    t.confirm_code = get("task.confirm_code");
    if (t.confirm_code.size() < 8 || t.confirm_code.size() > 32 || !all_of(t.confirm_code, [](int c) { return std::isxdigit(c); }))
        reject("task.confirm_code 必须是 8 到 32 位十六进制数");
    for (auto& ch : t.confirm_code) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (values.count("task.bypass_win11_checks")) {
        const auto v = values.at("task.bypass_win11_checks");
        if (v != "yes" && v != "no") reject("task.bypass_win11_checks 必须是 yes 或 no");
        t.bypass_win11_checks = v == "yes";
    }
    if (values.count("task.copy_drivers")) {
        const auto v = values.at("task.copy_drivers");
        if (v != "yes" && v != "no") reject("task.copy_drivers 必须是 yes 或 no");
        t.copy_drivers = v == "yes";
    }
    if (values.count("task.boot_menu")) {
        t.boot_menu = values.at("task.boot_menu");
        if (t.boot_menu != "legacy" && t.boot_menu != "standard") reject("task.boot_menu 必须是 legacy 或 standard");
    }

    if (values.count("image.medium")) {
        if (values.at("image.medium") != "yes") reject("image.medium 只能写 yes");
        if (values.count("image.partition")) reject("image.partition 和 image.medium 只能写一个");
        t.from_medium = true;
        // Both need a partition that the running Windows can write to; WinPE has neither to offer.
        if (t.copy_drivers) reject("image.medium 不能与 copy_drivers 一起用");
        if (values.count("target.carve_from")) reject("image.medium 不能与 carve_from 一起用");
    } else {
        t.image_partition = get("image.partition");
        check_token("image.partition", t.image_partition);
    }
    t.image_path = get("image.path");
    if (t.image_path.size() < 2 || t.image_path.size() > 200 || t.image_path[0] != '\\' ||
        t.image_path.find("..") != std::string::npos || t.image_path.find_first_of(":/;*?\"<>|") != std::string::npos ||
        t.image_path.find("\\\\") != std::string::npos)
        reject("image.path 必须是以 \\ 开头的分区内相对路径，且不含 .. 或特殊字符");
    const auto lower_path = [&] { std::string s = t.image_path; for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }();
    const auto extension = lower_path.size() < 4 ? std::string() : lower_path.substr(lower_path.size() - 4);
    if (extension != ".wim" && extension != ".esd" && extension != ".swm") reject("image.path 必须指向 .wim、.esd 或 .swm 文件");
    const auto index = number("image.index", get("image.index"));
    if (index > 256) reject("image.index 超出范围");
    t.image_index = static_cast<unsigned>(index);
    t.image_architecture = get("image.architecture");
    if (t.image_architecture != "x86" && t.image_architecture != "x64") reject("image.architecture 必须是 x86 或 x64");
    if (portable && t.image_architecture != "x64") reject("portable 模式只支持 x64 镜像");
    t.image_size = number("image.size", get("image.size"));
    t.image_sha256 = digest("image.sha256", get("image.sha256"));
    for (unsigned n = 2; n <= kMaxImageParts; ++n) {
        const auto key = "image.part" + std::to_string(n);
        if (!values.count(key)) continue;
        if (extension != ".swm") reject(key + " 只用于分卷镜像 .swm");
        if (t.more_parts.size() != n - 2) reject("分卷编号不连续，缺少 image.part" + std::to_string(t.more_parts.size() + 2));
        const auto& v = values.at(key);
        const auto space = v.find(' ');
        if (space == std::string::npos) reject(key + " 必须是「大小 SHA-256」");
        t.more_parts.push_back({number(key, v.substr(0, space)), digest(key, trim(v.substr(space)))});
    }

    if (portable) {
        for (const char* key : {"partition", "carve_from", "carve_bytes", "clear", "allow_encrypted"})
            if (values.count(std::string("target.") + key)) reject("portable 模式不能写 target." + std::string(key));
        t.target_disk = get("target.disk");
        check_disk_token("target.disk", t.target_disk);
        if (values.count("target.local_disks")) {
            const auto v = values.at("target.local_disks");
            if (v != "yes" && v != "no") reject("target.local_disks 必须是 yes 或 no");
            t.local_disks = v == "yes";
        }
    } else if (values.count("target.disk") || values.count("target.local_disks")) {
        reject("target.disk 和 target.local_disks 只用于 portable 模式");
    } else if (values.count("target.carve_from") || values.count("target.carve_bytes")) {
        if (values.count("target.partition")) reject("target.partition 和 target.carve_from 只能写一个");
        t.carve_from = get("target.carve_from");
        check_token("target.carve_from", t.carve_from);
        t.carve_bytes = number("target.carve_bytes", get("target.carve_bytes"));
        if (t.carve_bytes % (1ULL << 20)) reject("target.carve_bytes 必须是整 MiB");
        if (t.mode != "dual") reject("target.carve_from 只用于保留原系统的安装");
        if (values.count("target.clear") || values.count("target.allow_encrypted")) reject("target.carve_from 不能与 clear 或 allow_encrypted 一起用");
    } else {
        t.target_partition = get("target.partition");
        check_token("target.partition", t.target_partition);
    }
    t.target_label = get("target.label");
    if (t.target_label.size() > 32 || t.target_label.find_first_of("*?/\\|,;:+=<>[]\"\t") != std::string::npos)
        reject("target.label 最长 32 字节，且不能含特殊字符");
    t.required_bytes = number("target.required_bytes", get("target.required_bytes"));
    if (!t.carve_from.empty() && t.carve_bytes < t.required_bytes) reject("target.carve_bytes 小于 target.required_bytes");
    if (values.count("target.clear")) {
        const auto v = values.at("target.clear");
        if (v != "format" && v != "files") reject("target.clear 必须是 format 或 files");
        t.clear_files = v == "files";
    }
    if (values.count("target.allow_encrypted")) {
        const auto v = values.at("target.allow_encrypted");
        if (v != "yes" && v != "no") reject("target.allow_encrypted 必须是 yes 或 no");
        t.allow_encrypted = v == "yes";
        // Replacing the running Windows happens in WinPE, where its partition would be locked again.
        if (t.allow_encrypted && t.mode != "dual") reject("target.allow_encrypted = yes 只用于保留原系统的安装");
    }
    if (values.count("target.boot_name")) {
        t.boot_name = values.at("target.boot_name");
        if (t.boot_name.size() > 64 || !valid_menu_text(t.boot_name))
            reject("target.boot_name 最长 64 字节，须为 UTF-8 文本，且不能含控制字符、双引号或分号");
    }
    if (values.count("target.boot_locale")) {
        t.boot_locale = values.at("target.boot_locale");
        if (!valid_locale(t.boot_locale)) reject("target.boot_locale 必须是语言标记，例如 zh-CN 或 en-US");
    }

    if (portable) {   // everything else is made on that disk
        if (sections.count("boot") || sections.count("keep")) reject("portable 模式不能包含 [boot] 或 [keep]");
        return t;
    }
    t.boot_partition = get("boot.partition");
    check_token("boot.partition", t.boot_partition);

    const bool has_keep = values.count("keep.partition") > 0;
    if (t.mode == "dual") {
        if (!has_keep) reject("dual 模式必须在 [keep] 中给出要保留的现有 Windows 分区");
        t.keep_partition = get("keep.partition");
        check_token("keep.partition", t.keep_partition);
    } else if (has_keep || sections.count("keep")) {
        reject("replace 模式不能包含 [keep]");
    }

    // Role conflicts that need no disk access.
    if (!t.carve_from.empty()) {
        if (t.carve_from != t.keep_partition) reject("target.carve_from 必须就是要保留的系统分区");
        return t;   // the target does not exist yet, so nothing can be on it
    }
    const bool boot_here = t.target_partition == t.boot_partition, payload_here = t.target_partition == t.image_partition;
    if (boot_here && (t.firmware != "bios" || t.mode != "replace")) reject("目标分区与引导分区相同");
    if (t.clear_files) {
        // The only cases in which something on the target has to survive, and then only where it is kept.
        if (t.mode != "replace") reject("target.clear = files 只用于覆盖当前系统");
        if (!payload_here && !boot_here) reject("target.clear = files 只用于载荷或启动文件就在目标分区的情况，否则应当格式化");
        if (payload_here && lower_path.rfind("\\jy\\", 0) != 0) reject("target.clear = files 时载荷必须在 \\JY\\ 里，其他位置会被清空");
    } else {
        // The partition that starts the computer may only be formatted while there is nothing on it yet that
        // does (a freshly partitioned disk). Whether that is so takes a look at it: check_roles.
        if (payload_here) reject("安装载荷位于将被清空的目标分区");
    }
    if (!t.keep_partition.empty() && t.keep_partition == t.target_partition) reject("要保留的系统分区与目标分区相同");
    return t;
}

}  // namespace jy
