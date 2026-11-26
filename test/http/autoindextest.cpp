/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2022  LiteSpeed Technologies, Inc.                 *
*                                                                            *
*    This program is free software: you can redistribute it and/or modify    *
*    it under the terms of the GNU General Public License as published by    *
*    the Free Software Foundation, either version 3 of the License, or       *
*    (at your option) any later version.                                     *
*                                                                            *
*    This program is distributed in the hope that it will be useful,         *
*    but WITHOUT ANY WARRANTY; without even the implied warranty of          *
*    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the            *
*    GNU General Public License for more details.                            *
*                                                                            *
*    You should have received a copy of the GNU General Public License       *
*    along with this program. If not, see http://www.gnu.org/licenses/.      *
*****************************************************************************/
#ifdef RUN_TEST
#include <http/autoindex.h>
#include <http/handlertype.h>
#include <http/httpreq.h>
#include <http/httpmime.h>
#include <http/httpstatuscode.h>
#include <http/httpvhost.h>
#include <log4cxx/logsession.h>
#include <unittest-cpp/UnitTest++.h>

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

class AutoIndexRequest : public HttpReq, public LogSession
{
public:
    virtual const char *buildLogId()
    {
        appendLogId("AutoIndexTest", true);
        return m_logId.ptr;
    }

    AutoIndexRequest()
    {
        reset(0);
        setILog(this);
        appendLogId("AutoIndexTest");
    }
};

struct AutoIndexFixture
{
    HttpMime mime;
    HttpMime *oldMime;
    HttpVHost vhost;
    char root[PATH_MAX];
    char pathBuf[PATH_MAX];
    AutoBuf page;
    AutoIndexRequest req;

    AutoIndexFixture() : oldMime(HttpMime::getMime()), vhost("autoindex-test")
    {
        root[0] = 0;
        char dir[] = "/tmp/ols-autoindex-XXXXXX";
        char *created = mkdtemp(dir);
        CHECK(created != NULL);
        if (!created)
            return;
        snprintf(root, sizeof(root), "%s/", created);
        if (!oldMime)
            HttpMime::setMime(&mime);
        HttpMime::initBlank();
        if (!HttpMime::getMime()->getDefault())
            HttpMime::getMime()->initDefault();
        CHECK_EQUAL(0, vhost.setDocRoot(root));
        vhost.setVhRoot(root);
        CHECK_EQUAL(0, vhost.getRootContext().initMIME());
        CHECK(vhost.addContext("/", HandlerType::HT_NULL,
                              root, NULL, 1) != NULL);
        vhost.getRootContext().setAutoIndex(1);
        vhost.contextInherit();
        vhost.followSymLink(LS_NEVER_FOLLOW);
        vhost.restrained(1);
        req.setVHost(&vhost);
    }

    ~AutoIndexFixture()
    {
        DIR *dir = opendir(root);
        if (dir)
        {
            struct dirent *de;
            while ((de = readdir(dir)) != NULL)
            {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                    continue;
                const char *entryPath = path(de->d_name);
                if (unlink(entryPath) != 0)
                    rmdir(entryPath);
            }
            closedir(dir);
        }
        rmdir(root);
        if (!oldMime)
            HttpMime::setMime(NULL);
    }

    const char *path(const char *name)
    {
        snprintf(pathBuf, sizeof(pathBuf), "%s%s", root, name);
        return pathBuf;
    }

    int find(const char *text)
    {
        const char *found = strstr(page.begin(), text);
        return found ? found - page.begin() : INT_MAX;
    }

    void file(const char *name, const char *data)
    {
        int fd = open(path(name), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        if (fd >= 0)
        {
            CHECK_EQUAL((ssize_t)strlen(data), write(fd, data, strlen(data)));
            close(fd);
        }
    }

    int resolve(const char *uri = "/")
    {
        int ret = req.setCurrentURL(uri, strlen(uri), 1);
        if (!ret)
            ret = req.processContext();
        if (!ret)
            ret = req.processContextPath();
        return ret;
    }

    int generate(const char *uri = "/")
    {
        int ret = resolve(uri);
        if (!ret)
            ret = AutoIndex::generate(req, page);
        CHECK(page.append("", 1) >= 0);
        return ret;
    }
};

SUITE(AutoIndexTest)
{
    TEST_FIXTURE(AutoIndexFixture, emptyAndDisabled)
    {
        CHECK_EQUAL(0, generate());
        CHECK(find("Index of /") != INT_MAX);
        CHECK(find("/_autoindex/assets/css/autoindex.css") != INT_MAX);
        CHECK(find("id=\"table-content\"") != INT_MAX);
        CHECK(find("/_autoindex/assets/js/autoindex.js") != INT_MAX);
        CHECK(find("Parent Directory") == INT_MAX);
        CHECK(req.getContextState(NATIVE_AUTOINDEX));
        CHECK_EQUAL(root, req.getRealPath()->c_str());
        int len;
        CHECK(req.getEnv("LS_AI_PATH", 10, len) == NULL);
        vhost.getContext("/", 1)->setAutoIndex(0);
        CHECK_EQUAL(SC_404, resolve());
        CHECK(!req.getContextState(NATIVE_AUTOINDEX));
        CHECK_EQUAL(SC_403, AutoIndex::generate(req, page));
    }

    TEST_FIXTURE(AutoIndexFixture, escapingAndIgnore)
    {
        file("a<&\"' #?%.txt", "123");
        file(".hidden", "");
        file("backup~", "");
        file("private.txt", "");
        file("compressed.lsz", "");
        file("compressed.lsb", "");
        file("compressed.lzs", "");
        file("README", "<script>alert('readme')</script>");
        file("HEADER.html", "<h2>Header & text</h2>");
        req.addEnv("LS_AI_INDEX_IGNORE", 18, "private*", 8);
        CHECK_EQUAL(0, generate());
        CHECK(find("href=\"./a%3C%26%22%27%20%23%3F%25.txt\"") != INT_MAX);
        CHECK(find("a&lt;&amp;&quot;&#39; #?%.txt") != INT_MAX);
        CHECK(find("&lt;h2&gt;Header &amp; text&lt;/h2&gt;") != INT_MAX);
        CHECK(find("&lt;script&gt;alert(&#39;readme&#39;)&lt;/script&gt;") != INT_MAX);
        CHECK(find("<script>alert") == INT_MAX);
        CHECK(find("private.txt") == INT_MAX);
        CHECK(find(".hidden") == INT_MAX);
        CHECK(find("backup~") == INT_MAX);
        CHECK(find("compressed.") == INT_MAX);
        CHECK(find("href=\"./README") == INT_MAX);
    }

    TEST_FIXTURE(AutoIndexFixture, sortAndPlain)
    {
        file("Alpha", "12345");
        file("beta", "1");
        CHECK_EQUAL(0, mkdir(path("zdir"), 0755));
        CHECK_EQUAL(0, generate("/?ND"));
        CHECK(find(">zdir<") < find(">beta<"));
        CHECK(find(">beta<") < find(">Alpha<"));
        CHECK_EQUAL(0, generate("/?SA"));
        CHECK(find(">beta<") < find(">Alpha<"));
        CHECK_EQUAL(0, generate("/?SD"));
        CHECK(find(">Alpha<") < find(">beta<"));
        struct timespec times[2] = { { 10, 0 }, { 10, 0 } };
        CHECK_EQUAL(0, utimensat(AT_FDCWD, path("beta"), times, 0));
        CHECK_EQUAL(0, generate("/?MA"));
        CHECK(find(">beta<") < find(">Alpha<"));
        CHECK_EQUAL(0, generate("/?MD"));
        CHECK(find(">Alpha<") < find(">beta<"));
        CHECK_EQUAL(0, generate("/?invalid"));
        CHECK(find(">Alpha<") < find(">beta<"));
        req.addEnv("LS_FI_OFF", 9, "1", 1);
        CHECK_EQUAL(0, generate());
        CHECK(find("Last Modified") == INT_MAX);
    }

    TEST_FIXTURE(AutoIndexFixture, indexAndSlashTakePrecedence)
    {
        CHECK_EQUAL(0, mkdir(path("sub"), 0700));
        CHECK_EQUAL(SC_301, resolve("/sub"));
        CHECK_EQUAL(0, generate("/sub/"));
        CHECK(find("Parent Directory") != INT_MAX);
        vhost.getContext("/", 1)->setAutoIndex(0);
        vhost.getRootContext().addDirIndexes("index.html");
        file("index.html", "index content");
        CHECK_EQUAL(0, resolve());
        CHECK(!req.getContextState(NATIVE_AUTOINDEX));
        CHECK_EQUAL(path("index.html"), req.getRealPath()->c_str());
    }

    TEST_FIXTURE(AutoIndexFixture, linksAndSpecialFiles)
    {
        file("target", "public");
        CHECK_EQUAL(0, symlink("target", path("link")));
        CHECK_EQUAL(0, symlink("target", path("HEADER")));
        CHECK_EQUAL(0, symlink("/etc/passwd", path("outside")));
        CHECK_EQUAL(0, symlink("missing", path("broken")));
        CHECK_EQUAL(0, mkfifo(path("README"), 0600));
        CHECK_EQUAL(0, mkfifo(path("pipe"), 0600));
        CHECK_EQUAL(0, generate());
        CHECK(find(">link<") == INT_MAX);
        CHECK(find(">pipe<") == INT_MAX);
        CHECK(find("public") == INT_MAX);
        vhost.followSymLink(LS_ALWAYS_FOLLOW);
        CHECK_EQUAL(0, generate());
        CHECK(find(">link<") != INT_MAX);
        CHECK(find(">outside<") == INT_MAX);
        CHECK(find(">broken<") == INT_MAX);
        CHECK(find("public") == INT_MAX);
        CHECK_EQUAL(0, symlink("/tmp", path("external-dir")));
        CHECK_EQUAL(SC_403, resolve("/external-dir/"));
        vhost.followSymLink(LS_NEVER_FOLLOW);
        CHECK_EQUAL(SC_403, resolve("/external-dir/"));
    }

    TEST_FIXTURE(AutoIndexFixture, includeAndEntryLimits)
    {
        char huge[65538];
        memset(huge, 'X', sizeof(huge) - 1);
        huge[sizeof(huge) - 1] = 0;
        file("HEADER", huge);
        CHECK_EQUAL(0, generate());
        CHECK(find("XXXX") == INT_MAX);
        //Ignored names count toward the scan cap, too.
        for (int i = 0; i < 10001; ++i)
        {
            char name[32];
            snprintf(name, sizeof(name), ".ignored-%d", i);
            file(name, "");
        }
        CHECK_EQUAL(SC_503, generate());
    }

    TEST_FIXTURE(AutoIndexFixture, rejectsDirectoryReplacementAfterMapping)
    {
        char oldPath[PATH_MAX];
        CHECK_EQUAL(0, mkdir(path("swap"), 0755));
        CHECK_EQUAL(0, resolve("/swap/"));
        snprintf(oldPath, sizeof(oldPath), "%sswap-old", root);
        CHECK_EQUAL(0, rename(path("swap"), oldPath));
        CHECK_EQUAL(0, mkdir(path("swap"), 0755));
        CHECK_EQUAL(SC_403, AutoIndex::generate(req, page));
    }

    TEST_FIXTURE(AutoIndexFixture, boundsIgnorePatterns)
    {
        char pattern[257];
        memset(pattern, 'a', sizeof(pattern) - 1);
        pattern[sizeof(pattern) - 1] = 0;
        req.addEnv("LS_AI_INDEX_IGNORE", 18, pattern, sizeof(pattern) - 1);
        CHECK_EQUAL(SC_503, generate());
    }

    TEST_FIXTURE(AutoIndexFixture, boundsIgnorePatternCount)
    {
        char patterns[130];
        char *p = patterns;
        for (int i = 0; i < 65; ++i)
        {
            if (i)
                *p++ = ' ';
            *p++ = 'a';
        }
        *p = 0;
        req.addEnv("LS_AI_INDEX_IGNORE", 18, patterns, p - patterns);
        CHECK_EQUAL(SC_503, generate());
    }
}
#endif
