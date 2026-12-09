/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2026  LiteSpeed Technologies, Inc.                 *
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

/* Rewrite rules that read a file (an auto-loaded .htaccess, or inline rules
 * with RewriteFile, at context or vhost level) are only marked pending at
 * configuration and loaded on first use. These tests check that nothing is
 * read before that, that rules keep their order, that a loaded RewriteEngine
 * setting reaches child contexts, and that a relative RewriteFile resolves
 * against the vhost's document root. */

#include <http/handlertype.h>
#include <http/httpcontext.h>
#include <http/httpvhost.h>
#include <http/rewritemap.h>
#include <http/rewriterule.h>
#include <http/rewriterulelist.h>
#include <main/configctx.h>
#include <main/mainserverconfig.h>
#include <util/xmlnode.h>
#include "unittest-cpp/UnitTest++.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{

struct DocRoot
{
    char path[PATH_MAX];        //with a trailing '/'
    char base[PATH_MAX];
    DocRoot()
    {
        snprintf(base, sizeof(base), "htaccessdefer.XXXXXX");
        path[0] = 0;
        char abs[PATH_MAX];
        if (mkdtemp(base) && realpath(base, abs))
        {
            snprintf(base, sizeof(base), "%s", abs);
            snprintf(path, sizeof(path), "%s/", abs);
        }
    }
    ~DocRoot()
    {
        if (base[0])
        {
            char cmd[PATH_MAX + 32];
            snprintf(cmd, sizeof(cmd), "rm -rf -- '%s'", base);
            if (system(cmd)) {}
        }
    }
    void write(const char *name, const char *text) const
    {
        char file[PATH_MAX];
        snprintf(file, sizeof(file), "%s%s", path, name);
        int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd != -1)
        {
            if (::write(fd, text, strlen(text))) {}
            close(fd);
        }
    }
};

//bestMatch() edits the URI in place while matching, as request buffers allow.
HttpContext *match(HttpVHost &vhost, const char *pURI)
{
    char uri[256];
    snprintf(uri, sizeof(uri), "%s", pURI);
    return vhost.bestMatch(uri, strlen(uri));
}

int countRules(const HttpContext *pContext)
{
    int n = 0;
    if (pContext->getRewriteRules())
        for (const RewriteRule *p = pContext->getRewriteRules()->begin(); p;
             p = (const RewriteRule *)p->next())
            ++n;
    return n;
}

const char *ruleType(const HttpContext *pContext, int index)
{
    const RewriteRule *p = pContext->getRewriteRules()
                           ? pContext->getRewriteRules()->begin() : NULL;
    while (p && index-- > 0)
        p = (const RewriteRule *)p->next();
    return (p && p->getMimeType()) ? p->getMimeType() : "";
}

}


TEST(RewriteMapResolvesConfiguredFiles)
{
    DocRoot doc;
    CHECK(doc.path[0] != 0);
    doc.write("site.map", "key resolved\n");
    doc.write("maps.xml",
              "<rewrite><map><name>a</name><location>txt:site.map</location></map>"
              "<map><name>b</name><location>rnd:$SERVER_ROOT/site.map</location></map>"
              "</rewrite>");
    char xml[PATH_MAX], error[256];
    snprintf(xml, sizeof(xml), "%smaps.xml", doc.path);
    XmlTreeBuilder builder;
    XmlNode *node = builder.parse(xml, error, sizeof(error));
    CHECK(node != NULL);
    if (!node)
        return;

    ConfigCtx config;
    MainServerConfig &server = MainServerConfig::getInstance();
    AutoStr savedRoot(server.getServerRoot() ? server.getServerRoot() : "");
    server.setServerRoot(doc.path);
    HttpVHost vh("rewrite-map-config");
    vh.configRewriteMap(node);
    server.setServerRoot(savedRoot.c_str());
    delete node;
    const RewriteMapList *maps = vh.getRewriteMaps();
    CHECK(maps != NULL);
    if (!maps)
        return;
    const char *names[] = { "a", "b" };
    for (const char *key : names)
    {
        RewriteMapList::iterator iter = maps->find(key);
        CHECK(iter != maps->end());
        if (iter != maps->end())
        {
            char value[32];
            CHECK_EQUAL(8, iter.second()->lookup("key", 3, value, sizeof(value)));
            CHECK(memcmp(value, "resolved", 8) == 0);
        }
    }
}


TEST(HtaccessDefer_loadedOnFirstMatchInOrder)
{
    DocRoot doc;
    CHECK(doc.path[0] != 0);
    char blogDir[PATH_MAX];
    snprintf(blogDir, sizeof(blogDir), "%sblog/", doc.path);
    CHECK(mkdir(blogDir, 0755) == 0);
    doc.write(".htaccess",
              "RewriteEngine On\n"
              "RewriteRule ^one$ /two [T=text/htaccess]\n"
              "RewriteFile extra.rules\n");
    doc.write("extra.rules", "RewriteRule ^three$ /four [T=text/extra]\n");

    HttpVHost vhost("htaccess-defer-test");
    vhost.enableAutoLoadHt(1);
    vhost.setDocRoot(doc.path);
    HttpContext *root = vhost.addContext("/", HandlerType::HT_NULL,
                                         doc.path, NULL, 1);
    HttpContext *blog = vhost.addContext("/blog/", HandlerType::HT_NULL,
                                         blogDir, NULL, 1);
    CHECK(root != NULL && blog != NULL);
    if (!root || !blog)
        return;
    char inlineRule[] = "RewriteRule ^inline$ /x [T=text/inline]";
    root->configRewriteRule(NULL, inlineRule, NULL);
    vhost.contextInherit();

    //Configuration only marks it; nothing from .htaccess yet.
    vhost.deferRules(root);
    CHECK(root->isRulesPending());
    CHECK_EQUAL(1, countRules(root));
    CHECK(!(root->rewriteEnabled() & REWRITE_ON));
    CHECK(!(blog->rewriteEnabled() & REWRITE_ON));

    //The first request under /blog/ loads the ancestor's .htaccess.
    CHECK(match(vhost, "/blog/page") == blog);
    CHECK(!root->isRulesPending());
    CHECK_EQUAL(3, countRules(root));
    CHECK_EQUAL("text/inline", ruleType(root, 0));
    CHECK_EQUAL("text/htaccess", ruleType(root, 1));
    CHECK_EQUAL("text/extra", ruleType(root, 2));
    CHECK(root->rewriteEnabled() & REWRITE_ON);
    CHECK(blog->rewriteEnabled() & REWRITE_ON);

    //Loaded once per process.
    CHECK(match(vhost, "/index.html") == root);
    CHECK_EQUAL(3, countRules(root));
}


TEST(HtaccessDefer_missingOrUnreadableHtaccess)
{
    DocRoot doc;
    CHECK(doc.path[0] != 0);
    HttpVHost vhost("htaccess-defer-missing-test");
    vhost.enableAutoLoadHt(1);
    vhost.setDocRoot(doc.path);
    HttpContext *root = vhost.addContext("/", HandlerType::HT_NULL,
                                         doc.path, NULL, 1);
    CHECK(root != NULL);
    if (!root)
        return;
    vhost.contextInherit();

    vhost.deferRules(root);
    CHECK(match(vhost, "/a") == root);
    CHECK(!root->isRulesPending());
    CHECK_EQUAL(0, countRules(root));

    //An unreadable file is skipped. Root can read it anyway, so only check
    //this as another user.
    if (geteuid() != 0)
    {
        doc.write(".htaccess", "RewriteEngine On\nRewriteRule ^a$ /b\n");
        char file[PATH_MAX];
        snprintf(file, sizeof(file), "%s.htaccess", doc.path);
        CHECK(chmod(file, 0) == 0);
        vhost.deferRules(root);
        CHECK(match(vhost, "/a") == root);
        CHECK(!root->isRulesPending());
        CHECK_EQUAL(0, countRules(root));
        CHECK(!(root->rewriteEnabled() & REWRITE_ON));
    }
}


TEST(HtaccessDefer_inlineRewriteFileIsDeferred)
{
    DocRoot doc;
    CHECK(doc.path[0] != 0);
    char blogDir[PATH_MAX];
    snprintf(blogDir, sizeof(blogDir), "%sblog/", doc.path);
    CHECK(mkdir(blogDir, 0755) == 0);
    doc.write(".htaccess", "RewriteEngine On\n"
                           "RewriteRule ^one$ /two [T=text/htaccess]\n");

    HttpVHost vhost("htaccess-defer-inline-test");
    vhost.setDocRoot(doc.path);
    HttpContext *root = vhost.addContext("/", HandlerType::HT_NULL,
                                         doc.path, NULL, 1);
    HttpContext *blog = vhost.addContext("/blog/", HandlerType::HT_NULL,
                                         blogDir, NULL, 1);
    CHECK(root != NULL && blog != NULL);
    if (!root || !blog)
        return;

    const char rules[] = "RewriteRule ^inline$ /x [T=text/inline]\n"
                         "RewriteFile .htaccess\n"
                         "RewriteRule ^after$ /y [T=text/after]\n";
    CHECK_EQUAL(1, root->configRewriteRules(NULL, rules, 0));
    CHECK(root->isRulesPending());
    CHECK_EQUAL(0, countRules(root));
    vhost.deferRules(root);
    vhost.contextInherit();
    CHECK(!(blog->rewriteEnabled() & REWRITE_ON));

    CHECK(match(vhost, "/blog/x") == blog);
    CHECK(!root->isRulesPending());
    CHECK_EQUAL(3, countRules(root));
    CHECK_EQUAL("text/inline", ruleType(root, 0));
    CHECK_EQUAL("text/htaccess", ruleType(root, 1));
    CHECK_EQUAL("text/after", ruleType(root, 2));
    CHECK(blog->rewriteEnabled() & REWRITE_ON);
}


TEST(HtaccessDefer_vhostRulesWithRewriteFile)
{
    DocRoot doc;
    CHECK(doc.path[0] != 0);
    doc.write("vhost.rules", "RewriteRule ^v$ /w [T=text/vhost]\n");

    HttpVHost vhost("htaccess-defer-vhost-test");
    vhost.setDocRoot(doc.path);
    HttpContext *slash = vhost.addContext("/", HandlerType::HT_NULL,
                                          doc.path, NULL, 1);
    CHECK(slash != NULL);
    if (!slash)
        return;
    HttpContext &vhRoot = vhost.getRootContext();
    const char rules[] = "RewriteEngine On\nRewriteFile vhost.rules\n";
    CHECK_EQUAL(1, vhRoot.configRewriteRules(NULL, rules, 0));
    vhost.deferRules(&vhRoot);
    vhost.contextInherit();
    CHECK_EQUAL(0, countRules(&vhRoot));
    CHECK(!(slash->rewriteEnabled() & REWRITE_ON));

    //HttpSession::processVHostRewrite() loads them before using them.
    vhost.loadPendingRules(&vhRoot);
    CHECK(!vhRoot.isRulesPending());
    CHECK(!vhost.hasPendingRules());
    CHECK_EQUAL(1, countRules(&vhRoot));
    CHECK_EQUAL("text/vhost", ruleType(&vhRoot, 0));
    CHECK(vhRoot.rewriteEnabled() & REWRITE_ON);
    CHECK(slash->rewriteEnabled() & REWRITE_ON);
}



TEST(HtaccessDefer_vhostDomainOfItsOwn)
{
    DocRoot doc;
    CHECK(doc.path[0] != 0);
    doc.write("a.example.rules", "RewriteRule ^v$ /w [T=text/a]\n");
    doc.write("b.example.rules", "RewriteRule ^v$ /w [T=text/b]\n");

    HttpVHost vhost("htaccess-defer-domain-test");
    vhost.setDocRoot(doc.path);
    vhost.setVhDomain("a.example");
    HttpContext &vhRoot = vhost.getRootContext();
    const char rules[] = "RewriteFile $DOC_ROOT/$VH_DOMAIN.rules\n";
    CHECK_EQUAL(1, vhRoot.configRewriteRules(NULL, rules, 0));
    vhost.deferRules(&vhRoot);

    //The last vhost configured left its domain behind.
    ConfigCtx::setVhDomain("b.example");
    vhost.loadPendingRules(&vhRoot);
    CHECK_EQUAL(1, countRules(&vhRoot));
    CHECK_EQUAL("text/a", ruleType(&vhRoot, 0));
    ConfigCtx::setVhDomain("");
}


TEST(HtaccessDefer_rewriteFileInsideChroot)
{
    DocRoot doc;
    CHECK(doc.path[0] != 0);
    doc.write("vhost.rules", "RewriteRule ^v$ /w [T=text/vhost]\n");
    doc.write("abs.rules", "RewriteRule ^a$ /b [T=text/abs]\n");

    HttpVHost vhost("htaccess-defer-chroot-test");
    vhost.setDocRoot(doc.path);
    HttpContext &vhRoot = vhost.getRootContext();
    //A host path below the jail names the same file from inside it.
    char rules[PATH_MAX + 128];
    snprintf(rules, sizeof(rules), "RewriteFile vhost.rules\n"
             "RewriteFile /htaccess-defer-no-such-jail%sabs.rules\n", doc.path);
    CHECK_EQUAL(1, vhRoot.configRewriteRules(NULL, rules, 0));
    vhost.deferRules(&vhRoot);

    //Inside the jail the document root is already the path to open.
    MainServerConfig::getInstance().setChroot("/htaccess-defer-no-such-jail");
    ConfigCtx::setInChroot(1);
    vhost.loadPendingRules(&vhRoot);
    ConfigCtx::setInChroot(0);
    ((AutoStr2 *)MainServerConfig::getInstance().getpsChroot())->release();
    CHECK_EQUAL(2, countRules(&vhRoot));
    CHECK_EQUAL("text/vhost", ruleType(&vhRoot, 0));
    CHECK_EQUAL("text/abs", ruleType(&vhRoot, 1));
}

#endif
