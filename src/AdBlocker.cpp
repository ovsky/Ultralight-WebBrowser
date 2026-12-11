#include "AdBlocker.h"
#include "Utils.h"
#include <Ultralight/Ultralight.h>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <cstdio>

using namespace ultralight;

bool AdBlocker::LoadBlocklist(const std::string &path, bool append)
{
    std::ifstream in(path);
    if (!in.is_open())
        return false;

    std::lock_guard<std::mutex> lock(mtx_);
    if (!append)
    {
        blocked_hosts_.clear();
        url_substrings_.clear();
        url_globs_.clear();
    }

    std::string line;
    while (std::getline(in, line))
    {
        line = util::Trim(line);
        if (line.empty())
            continue;
        if (line[0] == '#')
            continue;

        // Adblock-style domain pattern: ||example.com^
        if (line.rfind("||", 0) == 0)
        {
            std::string dom = line.substr(2);
            // Trim at first '^' if present
            auto hat = dom.find('^');
            if (hat != std::string::npos)
                dom = dom.substr(0, hat);
            dom = util::Trim(dom);
            if (!dom.empty())
                AddBlockedHost(dom);
            continue;
        }

        // Hosts-file style: IP then domain
        {
            std::istringstream iss(line);
            std::string tok1, tok2;
            if (iss >> tok1)
            {
                if (tok1.find('.') != std::string::npos || tok1 == "::1")
                {
                    if (iss >> tok2)
                    {
                        AddBlockedHost(tok2);
                        continue;
                    }
                }
            }
        }

        // Plain domain without IP
        if (line.find('.') != std::string::npos && line.find(' ') == std::string::npos)
        {
            AddBlockedHost(line);
            continue;
        }

        // If contains wildcard, treat as glob, else as substring
        if (line.find('*') != std::string::npos || line.find('?') != std::string::npos)
            AddURLGlob(line);
        else
            AddURLSubstring(line);
    }

    return true;
}

int AdBlocker::LoadBlocklistsInDirectory(const std::string &dir_path)
{
    int count = 0;
#if __cplusplus >= 201703L
    try
    {
        for (const auto &entry : std::filesystem::directory_iterator(dir_path))
        {
            if (!entry.is_regular_file())
                continue;
            auto path = entry.path();
            if (path.extension() == ".txt")
            {
                if (LoadBlocklist(path.string(), true))
                    ++count;
            }
        }
    }
    catch (...)
    {
        // ignore directory errors
    }
#endif
    return count;
}

void AdBlocker::Clear()
{
    std::lock_guard<std::mutex> lock(mtx_);
    blocked_hosts_.clear();
    url_substrings_.clear();
    url_globs_.clear();
}

bool AdBlocker::OnNetworkRequest(View * /*caller*/, NetworkRequest &request)
{
    const bool enabled_local = enabled_.load(std::memory_order_relaxed);
    const bool log_all = log_all_requests_.load(std::memory_order_relaxed);

    // Fast path: disabled and not logging -> zero allocations, zero locks
    if (!enabled_local && !log_all)
        return true;

    auto proto = request.urlProtocol().utf8();
    const char *proto_c = proto.data();
    const bool is_local_scheme = proto_c &&
                                 (std::strcmp(proto_c, "file") == 0 ||
                                  std::strcmp(proto_c, "data") == 0 ||
                                  std::strcmp(proto_c, "about") == 0);

    if (!log_all && is_local_scheme)
        return true;

    auto host_ul = request.urlHost().utf8();
    std::string host = host_ul.data() ? util::ToLower(std::string(host_ul.data())) : std::string();

    if (log_all)
    {
        auto url_ul = request.url().utf8();
        auto method = request.httpMethod().utf8();
        std::fprintf(stderr, "[NET] %s %s (host: %s)\n",
                     method.data() ? method.data() : "GET",
                     url_ul.data() ? url_ul.data() : "",
                     host.c_str());
        if (!enabled_local || is_local_scheme)
            return true;
    }

    const bool log_blk = log_blocked_.load(std::memory_order_relaxed) || log_all;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!host.empty() && !blocked_hosts_.empty() && IsBlockedHost(host))
        {
            if (log_blk)
                std::fprintf(stderr, "AdBlock: BLOCKED host: %s\n", host.c_str());
            return false; // Block by domain
        }
        if (!url_substrings_.empty() || !url_globs_.empty())
        {
            auto url_ul = request.url().utf8();
            if (url_ul.data() && url_ul.data()[0] != '\0')
            {
                std::string url_lower = util::ToLower(std::string(url_ul.data()));
                if (IsBlockedURL(url_lower))
                {
                    if (log_blk)
                        std::fprintf(stderr, "AdBlock: BLOCKED url: %s\n", url_ul.data());
                    return false;
                }
            }
        }
    }

    return true; // Allow
}

void AdBlocker::AddBlockedHost(const std::string &host_raw)
{
    std::string h = util::ToLower(util::Trim(host_raw));
    if (h.empty())
        return;
    // strip leading dots
    while (!h.empty() && h.front() == '.')
        h.erase(h.begin());
    blocked_hosts_.insert(h);
}

void AdBlocker::AddURLSubstring(const std::string &needle_raw)
{
    std::string n = util::ToLower(util::Trim(needle_raw));
    if (n.empty())
        return;
    url_substrings_.push_back(n);
}

void AdBlocker::AddURLGlob(const std::string &pattern_raw)
{
    std::string p = util::ToLower(util::Trim(pattern_raw));
    if (p.empty())
        return;
    url_globs_.push_back(p);
}

bool AdBlocker::IsBlockedHost(const std::string &host) const
{
    // O(labels) exact + suffix hash lookup instead of O(N) table scan
    if (blocked_hosts_.find(host) != blocked_hosts_.end())
        return true;

    size_t dot = host.find('.');
    while (dot != std::string::npos && dot + 1 < host.size())
    {
        if (blocked_hosts_.find(host.substr(dot + 1)) != blocked_hosts_.end())
            return true;
        dot = host.find('.', dot + 1);
    }
    return false;
}

bool AdBlocker::IsBlockedURL(const std::string &url) const
{
    for (const auto &needle : url_substrings_)
    {
        if (url.find(needle) != std::string::npos)
            return true;
    }
    for (const auto &glob : url_globs_)
    {
        if (GlobMatch(url.c_str(), glob.c_str()))
            return true;
    }
    return false;
}

// Use util::ToLower and util::Trim from Utils.h

// Very simple glob matcher supporting '*' and '?'
bool AdBlocker::GlobMatch(const char *text, const char *pattern)
{
    // Based on recursive backtracking; fine for small pattern counts
    if (!pattern || !text)
        return false;
    const char *p = pattern;
    const char *t = text;
    const char *star = nullptr;
    const char *star_text = nullptr;
    while (*t)
    {
        if (*p == '?' || *p == *t)
        {
            ++p;
            ++t;
            continue;
        }
        if (*p == '*')
        {
            star = p++;
            star_text = t;
            continue;
        }
        if (star)
        {
            p = star + 1;
            t = ++star_text;
            continue;
        }
        return false;
    }
    while (*p == '*')
        ++p;
    return *p == '\0';
}
