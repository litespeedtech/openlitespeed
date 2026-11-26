/*
 * Copyright 2026 Lite Speed Technologies Inc, All Rights Reserved.
 * LITE SPEED PROPRIETARY/CONFIDENTIAL.
 */

'use strict';

// The runners exit once the application has been idle for its max idle time
// (LSAPI_PGRP_MAX_IDLE, else LSAPI_MAX_IDLE), and never while a request (also
// one the application takes as 'checkContinue' or 'checkExpectation') or an
// upgraded connection is open.

var childProcess = require('child_process');
var fs = require('fs');
var http = require('http');
var net = require('net');
var os = require('os');
var path = require('path');

var runners = process.argv.slice(2);
if (runners.length !== 2) {
    console.error('usage: node nodejsrunneridletest.js lsnode.js lsnodesm.js');
    process.exit(2);
}

var IDLE = 1;           // seconds
var testRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'ols-node-idle-'));
var sequence = 0;

fs.writeFileSync(path.join(testRoot, 'app.js'), [
    "var fs = require('fs');",
    "var http = require('http');",
    "var server = http.createServer(function(req, res) {",
    "    if (req.url === '/slow') {",
    "        setTimeout(function() { res.end('slow'); }, 2500);",
    "    } else {",
    "        res.end('ok');",
    "    }",
    "});",
    "// Handled here, so the server emits these instead of 'request'.",
    "server.on('checkContinue', function(req, res) {",
    "    res.writeContinue();",
    "    server.emit('request', req, res);",
    "});",
    "server.on('checkExpectation', function(req, res) {",
    "    setTimeout(function() { res.end('slow'); }, 2500);",
    "});",
    "server.on('upgrade', function(req, socket) {",
    "    socket.write('HTTP/1.1 101 Switching Protocols\\r\\n' +",
    "                 'Connection: Upgrade\\r\\nUpgrade: websocket\\r\\n\\r\\n');",
    "    socket.on('error', function() {});",
    "    socket.on('data', function() {});",
    "    socket.on('end', function() { socket.end(); });",
    "});",
    "server.listen(3000, function() {",
    "    fs.writeFileSync(process.env.TEST_READY_FILE, String(process.pid));",
    "});",
    "setInterval(function() {}, 1000);",
    ""
].join('\n'));


function sleep(ms) {
    return new Promise(function(resolve) { setTimeout(resolve, ms); });
}


function waitUntil(predicate, timeout, description) {
    var deadline = Date.now() + timeout;
    return new Promise(function(resolve, reject) {
        function check() {
            if (predicate()) {
                resolve();
            } else if (Date.now() >= deadline) {
                reject(new Error('timed out waiting for ' + description));
            } else {
                setTimeout(check, 25);
            }
        }
        check();
    });
}


function exited(runner) {
    return runner.exitCode !== null || runner.signalCode !== null;
}


function get(socketPath, urlPath, headers) {
    return new Promise(function(resolve, reject) {
        var req = http.request({ socketPath: socketPath, path: urlPath,
                                 headers: headers || {},
                                 agent: false }, function(res) {
            var body = '';
            res.setEncoding('ascii');
            res.on('data', function(chunk) { body += chunk; });
            res.on('end', function() { resolve(body); });
        });
        req.on('error', reject);
        req.end();
    });
}


async function startRunner(runnerPath, idleEnv) {
    sequence++;
    var socketPath = path.join(testRoot, 'idle-' + sequence + '.sock');
    var readyFile = path.join(testRoot, 'ready-' + sequence);
    var env = Object.assign({}, process.env, {
        LSNODE_BIND_SOCKET: '1',
        LSNODE_SOCKET: socketPath,
        LSNODE_CONSOLE_LOG: path.join(testRoot, 'console-' + sequence + '.log'),
        LSNODE_ROOT: testRoot,
        LSNODE_STARTUP_FILE: 'app.js',
        TEST_READY_FILE: readyFile
    });
    delete env.LSAPI_PGRP_MAX_IDLE;
    delete env.LSAPI_MAX_IDLE;
    delete env.LSNODE_KEEP_CHILDREN;
    Object.assign(env, idleEnv);
    var runner = childProcess.spawn(process.execPath, [runnerPath], {
        env: env,
        stdio: ['ignore', 'ignore', 'pipe']
    });
    runner.stderrText = '';
    runner.stderr.setEncoding('ascii');
    runner.stderr.on('data', function(chunk) { runner.stderrText += chunk; });
    runner.socketPath = socketPath;
    await waitUntil(function() {
        return fs.existsSync(readyFile) || exited(runner);
    }, 5000, path.basename(runnerPath) + ' to start');
    if (exited(runner)) {
        throw new Error(path.basename(runnerPath) + ' exited at startup: ' +
                        runner.stderrText);
    }
    runner.readyAt = Date.now();
    return runner;
}


function stop(runner) {
    if (!exited(runner)) {
        runner.kill('SIGKILL');
    }
}


async function expectIdleExit(runner, label, from) {
    // Not before the idle time has passed, and soon after it.
    await waitUntil(function() { return exited(runner); },
                    IDLE * 1000 + 3000, label + ' to exit when idle');
    var after = Date.now() - from;
    if (after < IDLE * 1000 - 100) {
        throw new Error(label + ': exited ' + after + ' ms after the last ' +
                        'activity, before the idle time');
    }
    if (runner.stderrText.indexOf('seconds, exit.') < 0) {
        throw new Error(label + ': no idle exit message: ' +
                        runner.stderrText);
    }
}


function expectRunning(runner, label) {
    if (exited(runner)) {
        throw new Error(label + ': exited (' + runner.exitCode + '/' +
                        runner.signalCode + ') ' + runner.stderrText);
    }
}


async function idleExit(runnerPath) {
    var label = path.basename(runnerPath) + ' idle';
    var runner = await startRunner(runnerPath,
                                   { LSAPI_PGRP_MAX_IDLE: String(IDLE) });
    try {
        await expectIdleExit(runner, label, runner.readyAt);
    } finally {
        stop(runner);
    }
}


async function fallbackMaxIdle(runnerPath) {
    var label = path.basename(runnerPath) + ' LSAPI_MAX_IDLE';
    var runner = await startRunner(runnerPath,
                                   { LSAPI_MAX_IDLE: String(IDLE) });
    try {
        await expectIdleExit(runner, label, runner.readyAt);
    } finally {
        stop(runner);
    }
}


async function busyKeepsRunning(runnerPath) {
    var label = path.basename(runnerPath) + ' busy';
    var runner = await startRunner(runnerPath,
                                   { LSAPI_PGRP_MAX_IDLE: String(IDLE) });
    try {
        var until = Date.now() + IDLE * 1000 * 2.5;
        while (Date.now() < until) {
            if (await get(runner.socketPath, '/') !== 'ok') {
                throw new Error(label + ': unexpected response');
            }
            await sleep(IDLE * 1000 / 3);
        }
        expectRunning(runner, label);
        await expectIdleExit(runner, label, Date.now());
    } finally {
        stop(runner);
    }
}


async function slowRequestKeepsRunning(runnerPath) {
    var label = path.basename(runnerPath) + ' slow request';
    var runner = await startRunner(runnerPath,
                                   { LSAPI_PGRP_MAX_IDLE: String(IDLE) });
    try {
        // Takes longer than the idle time to answer.
        if (await get(runner.socketPath, '/slow') !== 'slow') {
            throw new Error(label + ': unexpected response');
        }
        expectRunning(runner, label);
        await expectIdleExit(runner, label, Date.now());
    } finally {
        stop(runner);
    }
}


async function expectHeaderKeepsRunning(runnerPath, expect) {
    // The application's 'checkContinue' or 'checkExpectation' handler takes
    // longer than the idle time to answer.
    var label = path.basename(runnerPath) + ' Expect: ' + expect;
    var runner = await startRunner(runnerPath,
                                   { LSAPI_PGRP_MAX_IDLE: String(IDLE) });
    try {
        if (await get(runner.socketPath, '/slow',
                      { Expect: expect }) !== 'slow') {
            throw new Error(label + ': unexpected response');
        }
        expectRunning(runner, label);
        await expectIdleExit(runner, label, Date.now());
    } finally {
        stop(runner);
    }
}


async function upgradeKeepsRunning(runnerPath) {
    var label = path.basename(runnerPath) + ' upgraded connection';
    var runner = await startRunner(runnerPath,
                                   { LSAPI_PGRP_MAX_IDLE: String(IDLE) });
    var conn;
    try {
        // A WebSocket between messages: upgraded, open and silent.
        conn = net.connect(runner.socketPath);
        conn.on('error', function() {});
        var reply = '';
        conn.setEncoding('ascii');
        conn.on('data', function(chunk) { reply += chunk; });
        conn.write('GET /ws HTTP/1.1\r\nHost: localhost\r\n' +
                   'Connection: Upgrade\r\nUpgrade: websocket\r\n\r\n');
        if (process.versions.bun) {
            // Bun's upgraded socket does not deliver writes over a unix
            // socket; its 'upgrade' event is what is being tested here.
            await sleep(300);
        } else {
            await waitUntil(function() {
                return reply.indexOf('101') >= 0;
            }, 3000, label + ' 101 response');
        }
        await sleep(IDLE * 1000 * 2.5);
        expectRunning(runner, label);
        conn.destroy();
        await expectIdleExit(runner, label, Date.now());
    } finally {
        if (conn) {
            conn.destroy();
        }
        stop(runner);
    }
}


async function disabled(runnerPath, idleEnv, what) {
    var label = path.basename(runnerPath) + ' ' + what;
    var runner = await startRunner(runnerPath, idleEnv);
    try {
        await sleep(IDLE * 1000 + 2000);
        expectRunning(runner, label);
    } finally {
        stop(runner);
    }
}


function cleanup() {
    try {
        fs.rmSync(testRoot, { recursive: true, force: true });
    } catch (err) {
    }
}


(async function() {
    try {
        for (var i = 0; i < runners.length; i++) {
            await Promise.all([
                idleExit(runners[i]),
                fallbackMaxIdle(runners[i]),
                busyKeepsRunning(runners[i]),
                slowRequestKeepsRunning(runners[i]),
                expectHeaderKeepsRunning(runners[i], '100-continue'),
                expectHeaderKeepsRunning(runners[i], 'x-test'),
                upgradeKeepsRunning(runners[i]),
                disabled(runners[i], {}, 'no max idle'),
                disabled(runners[i], { LSAPI_PGRP_MAX_IDLE: '2147483647' },
                         'max idle INT_MAX'),
                disabled(runners[i], { LSAPI_PGRP_MAX_IDLE: '0',
                                       LSAPI_MAX_IDLE: String(IDLE) },
                         'max idle 0')
            ]);
        }
        console.log('Node runner idle exit tests passed');
    } finally {
        cleanup();
    }
})().catch(function(err) {
    console.error(err.stack || err);
    process.exitCode = 1;
});
