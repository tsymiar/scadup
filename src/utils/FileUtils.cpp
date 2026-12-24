#include "FileUtils.h"
#include <mutex>
#include <fstream>
#include <sstream>

#define LOG_TAG "FileUtils"
#include "logging.h"

static std::once_flag g_create_flag;
static std::shared_ptr<FileUtils> g_instance;

FileUtils& FileUtils::operator=(const FileUtils&) = default;

std::shared_ptr<FileUtils> FileUtils::instance()
{
    std::call_once(
        g_create_flag,
        []() {
            struct make_shared_enabler : FileUtils {};
            g_instance = std::make_shared<make_shared_enabler>();
        }
    );
    return g_instance;
}

std::string FileUtils::GetFileStringContent(const std::string& filename)
{
    std::string content{ };
    std::ifstream file(filename, std::ios::binary);
    if (!file.is_open()) {
        return content;
    }
    file.seekg(0, std::ios::end);
    std::streampos end = file.tellg();
    if (end >= 0) {
        size_t size = static_cast<size_t>(end);
        if (size > 0x1000000) {
            size = 0x1000000;
        }
        content.resize(size);
        file.seekg(0, std::ios::beg);
        if (size > 0) {
            file.read(&content[0], size);
            content.resize(static_cast<size_t>(file.gcount()));
        }
    }
    return content;
}

std::string FileUtils::getStrFile2string(const std::string& filename)
{
    std::string content{ };
    std::ifstream file(filename);
    if (file.is_open()) {
        content.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    return content;
}

static std::string trimField(const std::string& s)
{
    size_t first = 0;
    while (first < s.size() && (s[first] == ' ' || s[first] == '\t' || s[first] == '\r' || s[first] == '\n')) ++first;
    size_t last = s.size();
    while (last > first && (s[last - 1] == ' ' || s[last - 1] == '\t' || s[last - 1] == '\r' || s[last - 1] == '\n')) --last;
    return s.substr(first, last - first);
}

std::string FileUtils::getVariable(const std::string& url, const std::string& key)
{
    // Line-oriented exact key match: "PORT" must not match "REPORT=..." or a value
    std::istringstream lines(url);
    std::string line;
    while (std::getline(lines, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (trimField(line.substr(0, eq)) != key) continue;
        std::string val = line.substr(eq + 1);
        const size_t amp = val.find('&');
        if (amp != std::string::npos) val.resize(amp);
        return trimField(val);
    }
    return { };
}
