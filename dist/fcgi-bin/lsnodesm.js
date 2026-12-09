/*
 * Copyright 2002-2018 Lite Speed Technologies Inc, All Rights Reserved.
 * LITE SPEED PROPRIETARY/CONFIDENTIAL.
 */

var EventEmitter = require('events').EventEmitter;
var os = require('os');
var fs = require('fs');
var http = require('http');
var util = require('util');
var net = require('net');

var socketObject = process.env.LSNODE_BIND_SOCKET
    ? { path: process.env.LSNODE_SOCKET }
    : { fd: 0 };

/*
 * Child process supervision.
 *
 * An application may create its own child processes.  When this process goes
 * away those children have to go away as well, otherwise they are re-parented
 * to init and stay around forever, holding memory, sockets and, on a restart,
 * possibly the listening socket of the application.
 *
 *   - every child created through child_process is tracked and signaled when
 *     this process terminates in a way it can observe: normal exit, exit()
 *     call, uncaught exception, SIGTERM/SIGINT/SIGHUP/SIGQUIT.
 *   - children created with fork() additionally load this file through
 *     --require.  That copy only installs a watcher which terminates the child
 *     as soon as its parent is gone.  It is the only thing that covers a
 *     SIGKILL of the parent, where no handler of ours can run, and it applies
 *     to grandchildren as well because the child tracks its own children too.
 *
 * Children started with spawn()/exec() cannot be given that watcher - they are
 * not necessarily node processes - so for them only the observable paths above
 * are handled.
 *
 * Set LSNODE_KEEP_CHILDREN=1 to disable all of this.
 */
var PPID_ENV = 'LSNODE_GUARD_PPID';
var PARENT_CHECK_INTERVAL = 1000;
var LISTEN_SOCKET_CHECK_INTERVAL = 1000;
var FORCE_KILL_DELAY = 3000;
var IDLE_CHECK_INTERVAL = 1000;
var children = [];
var terminating = false;
var signalHandlers = null;
var signalDispatch = null;
var updatingSignals = false;
var signalUpdatePending = false;

if (require.main !== module) {
    // Loaded with --require into a child process, act as the watchdog only.
    // Read the parent pid first, supervising resets PPID_ENV to our own pid.
    var guardPpid = parseInt(process.env[PPID_ENV], 10);
    superviseChildProcesses();
    watchParent(guardPpid);
} else {
    module.isApplicationLoader = true;
    global.LsNode = new EventEmitter();
    superviseChildProcesses();
    startApplication();
}


function isKeepChildren() {
    var keep = process.env.LSNODE_KEEP_CHILDREN;
    return keep !== undefined && keep !== '' && keep !== '0';
}


function trackChild(child, detached) {
    if (!child || typeof child.on !== 'function') {
        return child;
    }
    for (var i = 0; i < children.length; i++) {
        if (children[i].child === child) {
            return child;
        }
    }
    var entry = { child: child, detached: detached === true };
    children.push(entry);
    updateSignalHandlers();
    function forget() {
        var idx = children.indexOf(entry);
        if (idx >= 0) {
            children.splice(idx, 1);
            updateSignalHandlers();
        }
    }
    child.on('exit', forget);
    // close also fires for a failed spawn that never emitted exit. Do not
    // install an error listener: that would swallow otherwise unhandled errors.
    child.on('close', forget);
    return child;
}


function updateSignalHandlers() {
    // Catching a signal in javascript replaces the default disposition of
    // dying immediately: the handler only runs once the event loop turns, so
    // a process stuck in a synchronous call or a long computation no longer
    // reacts to SIGTERM at all and the web server escalates to SIGKILL.
    // Only pay that price while there are children to clean up, and give the
    // default behavior back the moment the last child is gone.
    var signals = { SIGHUP: 1, SIGINT: 2, SIGQUIT: 3, SIGTERM: 15 };
    updatingSignals = true;
    try {
        if (children.length && !signalHandlers) {
            signalHandlers = {};
            Object.keys(signals).forEach(function(name) {
                signalHandlers[name] = function() {
                    // emit() snapshots the listeners BEFORE once/prependOnceListener
                    // wrappers remove themselves. A later signal gets a fresh snapshot.
                    var appOwned = signalDispatch && signalDispatch.name === name
                        ? signalDispatch.appOwned
                        : process.listenerCount(name) > 1;
                    if (appOwned) {
                        return;
                    }
                    // Exit with the conventional status; the exit hook signals children.
                    // This is an explicit exit, not restoration of the OS disposition.
                    process.exit(128 + signals[name]);
                };
            });
        }
        if (signalHandlers) {
            Object.keys(signalHandlers).forEach(function(name) {
                var handler = signalHandlers[name];
                var listeners = process.listeners(name);
                var installed = listeners.indexOf(handler) >= 0;
                var appOwned = listeners.some(function(listener) {
                    return listener !== handler;
                });
                // Bun's native signals can bypass process.emit. Avoid competing
                // with application handlers, including once/prependOnceListener.
                if (children.length && !appOwned) {
                    if (!installed) {
                        process.on(name, handler);
                    }
                } else if (installed) {
                    process.removeListener(name, handler);
                }
            });
            if (!children.length) {
                signalHandlers = null;
            }
        }
    } finally {
        updatingSignals = false;
    }
}


function observeSignalDispatch() {
    function listenersChanged(name) {
        if (updatingSignals || signalUpdatePending ||
            ['SIGHUP', 'SIGINT', 'SIGQUIT', 'SIGTERM'].indexOf(name) < 0) {
            return;
        }
        signalUpdatePending = true;
        // newListener runs before insertion. Defer changes until registration
        // or the current once-handler dispatch has completed.
        process.nextTick(function() {
            signalUpdatePending = false;
            updateSignalHandlers();
        });
    }
    process.on('newListener', listenersChanged);
    process.on('removeListener', listenersChanged);
    // A narrow wrapper on this process, not EventEmitter.prototype. Delegate
    // every event, argument, return value and exception to the previous emit.
    // This must remain in the process.emit chain; code that replaces emit
    // without delegating bypasses this observer and is not supported.
    var emit = process.emit;
    process.emit = function(name) {
        var handler = this === process && signalHandlers &&
            Object.prototype.hasOwnProperty.call(signalHandlers, name)
            ? signalHandlers[name] : null;
        if (!handler) {
            return emit.apply(this, arguments);
        }
        var listeners = process.listeners(name);
        var appOwned = false;
        for (var i = 0; i < listeners.length; i++) {
            if (listeners[i] !== handler) {
                appOwned = true;
                break;
            }
        }
        var previous = signalDispatch;
        signalDispatch = { name: name, appOwned: appOwned };
        try {
            return emit.apply(this, arguments);
        } finally {
            // Preserve the outer snapshot during nested synchronous emissions.
            signalDispatch = previous;
        }
    };
}


function readProcessTree() {
    // { ppid: [ pid, ... ] } of every process on the box, null when /proc is
    // not available.  Used to reach grandchildren, exec() for instance runs
    // the command under a shell and only that shell is a child of ours.
    var tree;
    try {
        var entries = fs.readdirSync('/proc');
        tree = {};
        for (var i = 0; i < entries.length; i++) {
            var name = entries[i];
            if (!/^[0-9]+$/.test(name)) {
                continue;
            }
            var ppid;
            try {
                var stat = fs.readFileSync('/proc/' + name + '/stat', 'ascii');
                // The command name is in parentheses and may itself contain
                // spaces and parentheses, ppid is the 2nd field after it.
                ppid = stat.substring(stat.lastIndexOf(')') + 2).split(' ')[1];
            } catch (err) {
                continue;       // Process went away while we were looking.
            }
            if (!ppid) {
                continue;
            }
            if (tree[ppid]) {
                tree[ppid].push(parseInt(name, 10));
            } else {
                tree[ppid] = [parseInt(name, 10)];
            }
        }
    } catch (err) {
        tree = null;
    }
    return tree;
}


function collectDescendants(pid, tree, found) {
    var kids = tree[String(pid)];
    for (var i = 0; kids && i < kids.length; i++) {
        if (found.indexOf(kids[i]) < 0) {
            found.push(kids[i]);
            collectDescendants(kids[i], tree, found);
        }
    }
    return found;
}


function getParentPid() {
    if (typeof process.ppid === 'number') {
        return process.ppid;
    }
    try {
        var stat = fs.readFileSync('/proc/self/stat', 'ascii');
        return parseInt(stat.substring(stat.lastIndexOf(')') + 2)
                        .split(' ')[1], 10);
    } catch (err) {
        return 0;
    }
}


function killChildren(signal) {
    // Called from a process 'exit' handler as well, must stay synchronous.
    var live = [];
    for (var i = 0; i < children.length; i++) {
        var child = children[i].child;
        if (child.pid && child.exitCode === null && child.signalCode === null) {
            live.push(children[i]);
        }
    }
    if (!live.length) {
        return;
    }

    var tree = readProcessTree();
    for (i = 0; i < live.length; i++) {
        var entry = live[i];
        var pids = tree ? collectDescendants(entry.child.pid, tree, []) : [];
        try {
            if (entry.detached) {
                // Own process group leader, take the whole group with it.
                process.kill(-entry.child.pid, signal);
            } else {
                entry.child.kill(signal);
            }
        } catch (err) {
            // Already gone or not ours anymore, nothing to do.
        }
        for (var j = 0; j < pids.length; j++) {
            try {
                process.kill(pids[j], signal);
            } catch (err) {
            }
        }
    }
}


function findOptions(args, from) {
    for (var i = from; i < args.length; i++) {
        if (args[i] && typeof args[i] === 'object' && !Array.isArray(args[i])) {
            return i;
        }
    }
    return -1;
}


function isDetached(args, from) {
    var idx = findOptions(args, from);
    return idx >= 0 && args[idx].detached === true;
}


function canPreload(execPath) {
    // The watchdog is preloaded with --require, which node understands and bun
    // takes as an alias of its own --preload.  A child that runs the binary we
    // are running always gets it, no guessing involved.  fork() may name some
    // other runtime through execPath; that one is judged by name, after
    // resolving symlinks, so a versioned install reached through something
    // like /opt/runtime/current is still recognized.  Anything left is started
    // untouched: losing the watchdog only costs a child its parent-death
    // check, while a flag an unknown runtime rejects costs it startup.
    if (!execPath || execPath === process.execPath) {
        return true;
    }
    var resolved = execPath;
    try {
        resolved = fs.realpathSync(execPath);
    } catch (err) {
    }
    return /^(node|bun)/.test(resolved.substring(resolved.lastIndexOf('/') + 1));
}


function superviseChildProcesses() {
    if (isKeepChildren()) {
        return;
    }

    observeSignalDispatch();

    var cp = require('child_process');
    var origSpawn = cp.spawn;
    var origFork = cp.fork;
    var origExec = cp.exec;
    var origExecFile = cp.execFile;

    // Inherited by every child unless it is given an environment of its own.
    process.env[PPID_ENV] = String(process.pid);

    cp.spawn = function(command) {
        return trackChild(origSpawn.apply(this, arguments),
                          isDetached(arguments, 1));
    };

    cp.execFile = function(file) {
        return trackChild(origExecFile.apply(this, arguments),
                          isDetached(arguments, 1));
    };

    // Some Node versions implement exec() through the exported execFile(),
    // while others call an internal function.  trackChild() de-duplicates the
    // former case.
    cp.exec = function(command) {
        return trackChild(origExec.apply(this, arguments),
                          isDetached(arguments, 1));
    };

    // execSync()/spawnSync() have been reaped by the time they return, so
    // fork() is the last one left.  Normalize its two valid signatures before
    // adding the preloader: fork(module[, options]) and
    // fork(module[, args][, options]).
    cp.fork = function(modulePath, args, options) {
        if (args === undefined || args === null) {
            args = [];
        } else if (typeof args === 'object' && !Array.isArray(args)) {
            options = args;
            args = [];
        }
        if (options === undefined || options === null) {
            options = {};
        }
        if (typeof options !== 'object' || Array.isArray(options)) {
            // Preserve Node's normal argument validation and error.
            return origFork.call(this, modulePath, args, options);
        }
        var opts = Object.assign({}, options);

        var execArgv = opts.execArgv || process.execArgv || [];
        if (canPreload(opts.execPath) && execArgv.indexOf(__filename) < 0) {
            opts.execArgv = execArgv.concat(['--require', __filename]);
        }
        if (opts.env) {
            // A private environment was given, our own copy of PPID_ENV would
            // not be inherited, put it in explicitly.
            opts.env = Object.assign({}, opts.env);
            opts.env[PPID_ENV] = String(process.pid);
        }
        return trackChild(origFork.call(this, modulePath, args, opts),
                          opts.detached === true);
    };

    process.on('exit', function() {
        killChildren('SIGTERM');
    });
    // Signal handlers are installed by updateSignalHandlers() when the first
    // child appears and removed again with the last one, see there for why.
}


function watchParent(ppid) {
    if (isKeepChildren() || !ppid) {
        return;
    }
    // The recorded pid is only meaningful in the parent's own pid namespace.
    // When getppid() matches it, ppid-watching is trustworthy: any later
    // change means the parent went away.  When it does not match at startup
    // the situation is ambiguous -- an intermediate process or a namespace
    // boundary (legitimate, keep running), OR the real parent already died
    // and a subreaper adopted us (must terminate).  A plain pid comparison
    // cannot tell these apart, and adopting the observed pid as the new
    // reference would silently accept a subreaper as our parent.
    //
    // The fork() IPC channel resolves the ambiguity: it stays open while the
    // real parent lives and closes ('disconnect') when it dies or calls
    // disconnect().  This watchdog is only preloaded into fork() children, so
    // the channel is normally present. We therefore trust ppid-watching only
    // when the baseline matches, and otherwise rely on the channel. PID 1 can
    // be a live container parent, and PID 0 can mean an invisible parent in
    // another namespace; neither alone proves that the parent died.
    var current = getParentPid();
    var trustPpid = (current === ppid);
    var timer;
    function checkParent() {
        var currentPpid = getParentPid();
        var gone = trustPpid
            ? (currentPpid && currentPpid !== ppid)
            : (process.connected !== true);
        if (!gone) {
            return;
        }
        if (timer) {
            clearInterval(timer);
        }
        process.removeListener('disconnect', checkParent);
        terminateSelf();
    }
    // With a matching PPID, deliberate IPC disconnect is harmless and polling
    // still detects parent death. With an ambiguous PPID, IPC must remain open:
    // absent/already closed IPC is not proof of a live parent. This deliberately
    // requires keeping IPC open in ambiguous setups.
    process.on('disconnect', checkParent);
    timer = setInterval(checkParent, PARENT_CHECK_INTERVAL);
    if (typeof timer.unref === 'function') {
        timer.unref();
    }
    checkParent();
}


function terminateSelf() {
    if (terminating) {
        return;
    }
    terminating = true;
    killChildren('SIGTERM');
    try {
        // Gives the application a chance to shut itself down cleanly, when it
        // has no handler of its own this exits immediately.
        process.kill(process.pid, 'SIGTERM');
    } catch (err) {
    }
    setTimeout(function() {
        killChildren('SIGKILL');
        process.exit(0);
    }, FORCE_KILL_DELAY);
}


function watchListeningSocket(path, boundSelf) {
    // A Unix-domain listener remains open after its directory entry is
    // unlinked.  A replacement listener also gets a different inode.  In both
    // cases this process is no longer the one LiteSpeed reaches by path, so do
    // not leave it serving inherited connections or consuming resources.
    var noWatch = process.env.LSNODE_NO_SOCKET_WATCH;
    if (noWatch !== undefined && noWatch !== '' && noWatch !== '0') {
        return;
    }
    var expected;
    try {
        expected = fs.lstatSync(path);
    } catch (err) {
        // In app-bind mode the socket was just created at this path, a
        // failure here is real.  With an inherited listener the path belongs
        // to the web server and may not be visible from this process at all
        // (a different mount namespace, for one); that is not a reason to
        // die, it only means nothing useful can be watched.
        if (boundSelf) {
            terminateSelf();
        }
        return;
    }
    if (!expected.isSocket()) {
        if (boundSelf) {
            terminateSelf();
        }
        return;
    }
    var timer = setInterval(function() {
        var current;
        try {
            current = fs.lstatSync(path);
        } catch (err) {
            // Permission changes and transient I/O failures do not establish
            // that the listener was removed. Retry those on the next tick.
            if (err.code !== 'ENOENT' && err.code !== 'ENOTDIR') {
                return;
            }
            clearInterval(timer);
            terminateSelf();
            return;
        }
        if (!current.isSocket() || current.dev !== expected.dev ||
            current.ino !== expected.ino) {
            clearInterval(timer);
            terminateSelf();
        }
    }, LISTEN_SOCKET_CHECK_INTERVAL);
    if (typeof timer.unref === 'function') {
        timer.unref();
    }
}


function getMaxIdleSecs() {
    // The web server passes the application's max idle time as
    // LSAPI_PGRP_MAX_IDLE (detached mode: the whole application, which is
    // this process), a hand-made configuration may only set LSAPI_MAX_IDLE.
    // Unset, not positive or INT_MAX ("never") disables the idle exit.
    var names = ['LSAPI_PGRP_MAX_IDLE', 'LSAPI_MAX_IDLE'];
    for (var i = 0; i < names.length; i++) {
        var value = process.env[names[i]];
        if (value === undefined || value === '') {
            continue;
        }
        var secs = parseInt(value, 10);
        return (secs > 0 && secs < 2147483647) ? secs : 0;
    }
    return 0;
}


function watchIdle(isBusy) {
    // Exit once nothing has used the application for its max idle time; the
    // web server starts it again on the next request.  Busy means a request
    // whose response has not finished or an upgraded connection still open;
    // either one sets the time the idle period counts from, when it starts
    // and when it ends.
    //
    // Returns null when there is no max idle time.  Otherwise begin() marks
    // the start of a request and returns the function that marks its end,
    // touch() records a request whose end cannot be observed, and isBusy(),
    // when given, is polled for work in progress.
    var maxIdleSecs = getMaxIdleSecs();
    if (!maxIdleSecs) {
        return null;
    }
    var active = 0;
    var lastActive = Date.now();
    function begin() {
        var done = false;
        active++;
        lastActive = Date.now();
        return function end() {
            if (!done) {
                done = true;
                active--;
                lastActive = Date.now();
            }
        };
    }
    function touch() {
        lastActive = Date.now();
    }
    var wasBusy = false;
    var timer = setInterval(function() {
        // The first poll that finds the work finished also counts, so the
        // idle period starts no earlier than the end of that work.
        var busy = isBusy ? isBusy() : false;
        if (busy || wasBusy) {
            lastActive = Date.now();
        }
        wasBusy = busy;
        if (active > 0 || terminating ||
            Date.now() - lastActive < maxIdleSecs * 1000) {
            return;
        }
        clearInterval(timer);
        console.error('lsnode: no request in ' + maxIdleSecs +
                      ' seconds, exit.');
        terminateSelf();
    }, IDLE_CHECK_INTERVAL);
    if (typeof timer.unref === 'function') {
        timer.unref();
    }
    return { begin: begin, touch: touch };
}


function watchServerIdle(server) {
    var idle = watchIdle(null);
    if (!idle) {
        return;
    }
    function track(emitter, events) {
        var end = idle.begin();
        for (var i = 0; i < events.length; i++) {
            emitter.once(events[i], end);
        }
    }
    // Watch through emit(), which runs ahead of every listener: one may
    // finish the response before a listener added after it would see it
    // start.  A request can arrive as 'checkContinue' or 'checkExpectation'
    // instead of 'request' when the application handles those, and a handler
    // may pass it on as 'request' later; each response is counted once.  An
    // upgraded connection (WebSocket) is busy until it closes; a listener of
    // our own for 'upgrade' would make the server hand over upgrade requests
    // the application expects as normal ones.  Plain connections are not
    // counted, Bun reports them only with their first request and never
    // their close.
    var tracked = new WeakSet();
    var emit = server.emit;
    server.emit = function(name, req, resOrSocket) {
        if ((name === 'request' || name === 'checkContinue' ||
             name === 'checkExpectation' || name === 'upgrade') &&
            resOrSocket && typeof resOrSocket.once === 'function' &&
            !tracked.has(resOrSocket)) {
            tracked.add(resOrSocket);
            track(resOrSocket,
                  name === 'upgrade' ? ['close'] : ['finish', 'close']);
        }
        return emit.apply(this, arguments);
    };
}


/*
 * Bun.serve() binds the port or unix socket named in its options, but
 * LiteSpeed only connects to LSNODE_SOCKET.  Serve the first call there
 * instead, the way customListen() does for http.Server.listen().  Bun's
 * node:http server is built on Bun.serve() too; it calls it after
 * customListen() has claimed the socket, so that call and any later one are
 * passed on unchanged.
 *
 * Bun cannot serve an inherited listener, so this applies only when the
 * application binds LSNODE_SOCKET itself (LSNODE_BIND_SOCKET).
 */
function hookBunServe() {
    var serve = Bun.serve;
    var path = process.env.LSNODE_BIND_SOCKET ? process.env.LSNODE_SOCKET : null;
    if (typeof serve !== 'function' || !path) {
        return;
    }
    Bun.serve = function(options) {
        if (LsNode.listenDone || !options ||
            (typeof options !== 'object' && typeof options !== 'function')) {
            return serve.apply(this, arguments);
        }
        LsNode.listenDone = true;
        return bunListen(serve, options, path);
    };
}


function bunListen(serve, options, path) {
    // Inherit from the application's options instead of copying them: a
    // framework object (Hono, Elysia) may define fetch() on its prototype.
    var lsOptions = Object.create(options);
    lsOptions.unix = path;
    lsOptions.port = undefined;
    lsOptions.hostname = undefined;
    lsOptions.tls = undefined;

    var server;
    var idle = watchIdle(function() {
        return server !== undefined &&
            (server.pendingRequests > 0 || server.pendingWebSockets > 0);
    });
    if (idle) {
        trackBunHandlers(lsOptions, options, idle.touch);
    }

    // Same socket handling as customListen(): drop a stale socket and bind it
    // group-writable (0660) for the web server.
    try { fs.unlinkSync(path); } catch (e) {}
    var mask = process.umask(0o117);
    try {
        server = serve.call(Bun, lsOptions);
    } finally {
        process.umask(mask);
    }
    try { fs.chmodSync(path, 0o660); } catch (e) {}
    watchListeningSocket(path, true);
    return server;
}


function trackBunHandlers(target, options, touch) {
    // Bun reports neither the start nor the end of a request.  A handler call
    // marks the start, and its return, throw or the settling of the promise
    // it returns marks the end; a synchronous handler blocks the idle poll,
    // so only the end tells that it ran.  A response body still streaming
    // after that keeps server.pendingRequests up, which the poll sees.  A
    // static route (a Response, a file, an HTML import) is answered by Bun
    // without running any handler, so its requests do not count as activity
    // and do not hold off the idle exit.
    function wrap(handler) {
        return function() {
            touch();
            var result;
            try {
                result = handler.apply(this, arguments);
            } finally {
                touch();
            }
            if (result && typeof result.then === 'function') {
                result.then(touch, touch);
            }
            return result;
        };
    }
    if (typeof options.fetch === 'function') {
        target.fetch = wrap(options.fetch);
    }
    var routes = options.routes;
    if (!routes || typeof routes !== 'object') {
        return;
    }
    var wrapped = {};
    Object.keys(routes).forEach(function(route) {
        var handler = routes[route];
        if (typeof handler === 'function') {
            wrapped[route] = wrap(handler);
        } else if (handler && Object.getPrototypeOf(handler) === Object.prototype) {
            // { GET: handler, POST: handler, ... }
            var methods = {};
            Object.keys(handler).forEach(function(method) {
                methods[method] = typeof handler[method] === 'function'
                    ? wrap(handler[method]) : handler[method];
            });
            wrapped[route] = methods;
        } else {
            wrapped[route] = handler;
        }
    });
    target.routes = wrapped;
}


function bunDefaultHandler(app) {
    // Run directly, Bun serves a default export that has a fetch() handler;
    // the default export of a CommonJS module is module.exports.
    var candidates = [app && app.default, app];
    for (var i = 0; i < candidates.length; i++) {
        var c = candidates[i];
        if (c && (typeof c === 'object' || typeof c === 'function') &&
            typeof c.fetch === 'function') {
            return c;
        }
    }
    return null;
}


function serveApplication(app) {
    if (LsNode.listenDone || !app) {
        return;
    }
    if (typeof app.listen === "function") {
        app.listen(3000);
    }
    if (!LsNode.listenDone && process.versions.bun) {
        var handler = bunDefaultHandler(app);
        if (handler) {
            Bun.serve(handler);
        }
    }
}


/*
 * Bun ignores fs.closeSync() on fds 0-2, so closing fd 1 and opening the log
 * does not put the log on fd 1: it opens on a higher fd and stdout stays the
 * descriptor this process was started with, the lscgid connection, which is
 * closed on the other end.  Bun's console.log() writes to fd 1 directly, the
 * output fails with EPIPE and is kept in memory to be retried.
 *
 * Move the log onto fd 1 with dup2() through bun:ffi.  If that is not
 * available, route console.log/info/debug and process.stdout.write to the log
 * instead; anything else writing to fd 1 still goes nowhere.
 */
function bunLibcNames() {
    switch (process.platform) {
    case 'darwin':
        return ['libSystem.B.dylib'];
    case 'freebsd':
        return ['libc.so.7'];
    default:
        var arch = { x64: 'x86_64', arm64: 'aarch64' }[process.arch]
                   || process.arch;
        return ['libc.so.6', 'libc.musl-' + arch + '.so.1', 'libc.so'];
    }
}

function bunDup2(oldFd, newFd) {
    var ffi;
    try {
        ffi = require('bun:ffi');
    } catch (e) {
        return false;
    }
    var names = bunLibcNames();
    for (var i = 0; i < names.length; ++i) {
        var lib;
        try {
            lib = ffi.dlopen(names[i], {
                dup2: { args: [ffi.FFIType.i32, ffi.FFIType.i32],
                        returns: ffi.FFIType.i32 }
            });
        } catch (e) {
            continue;
        }
        try {
            return lib.symbols.dup2(oldFd, newFd) === newFd;
        } finally {
            lib.close();
        }
    }
    return false;
}

function redirectBunStdout(consoleLog) {
    var fd;
    try {
        fd = fs.openSync(consoleLog, "a");
    } catch (e) {
        fd = fs.openSync('/dev/null', "a");
    }
    if (fd === 1)
        return;
    if (bunDup2(fd, 1)) {
        fs.closeSync(fd);
        return;
    }
    var write = function(chunk, encoding, callback) {
        if (typeof encoding === 'function') {
            callback = encoding;
            encoding = undefined;
        }
        try {
            fs.writeSync(fd, typeof chunk === 'string'
                             ? Buffer.from(chunk, encoding) : chunk);
        } catch (e) {}
        if (callback)
            process.nextTick(callback);
        return true;
    };
    var log = function() {
        write(util.format.apply(util, arguments) + '\n');
    };
    process.stdout.write = write;
    console.log = console.info = console.debug = log;
}

function startApplication() {
    var appRoot = process.env.LSNODE_ROOT || process.cwd();
    var startupFile = process.env.LSNODE_STARTUP_FILE || 'app.js';
    LsNode.listenDone = false;

    if (process.env.LSNODE_ROOT != undefined) {
        try {
            process.chdir(process.env.LSNODE_ROOT);
        } catch (err) {
            console.error("Error setting directory to: " + 
                          process.env.LSNODE_ROOT + ": " + err);
        }
    }
    if (!startupFile.startsWith('/')) {
        if (!appRoot.endsWith('/')) {
            appRoot = appRoot + '/';
        }
        startupFile = appRoot + startupFile;
    }

    process.title = 'lsnode:' + appRoot;

    var consoleLog = process.env.LSNODE_CONSOLE_LOG || '/dev/null';
    if (process.versions.bun) {
        redirectBunStdout(consoleLog);
    } else {
        fs.closeSync(1);
        try {
            fs.openSync(consoleLog, "a");
        } catch(e) {
            fs.openSync('/dev/null', "a");
        }
    }

    http.Server.prototype.realListen = http.Server.prototype.listen;
    http.Server.prototype.listen = customListen;
    http.Server.prototype.address = lsnode_address;
    if (process.versions.bun) {
        hookBunServe();
    }
    var app = startupFile.endsWith(".mjs")
        ? import(startupFile)
        : Promise.resolve(require(startupFile));
    app.then(serveApplication);
}


function lsnode_address() {
    return process.env.LSNODE_SOCKET;
}


function customListen(port) {
    function onListenError(error) {
        restoreBindMask();
        server.emit('error', error);
    }
    function restoreBindMask() {
        // Idempotent, listen() may fail synchronously, asynchronously, or not
        // at all; the mask must go back exactly once in every case, an
        // application that handles the error keeps running with it otherwise.
        if (lsBindMask !== undefined) {
            var mask = lsBindMask;
            lsBindMask = undefined;
            process.umask(mask);
        }
    }
    // The replacement for the listen call!
    var server = this;
    if (LsNode.listenDone) {
        console.error("http.Server.listen() was called more than once, ignore.");
        return server;
    }
    LsNode.listenDone = true;

    var listeners = server.listeners('request');
    var i;
    server.removeAllListeners('request');
    server.on('request', function(req) {
        req.connection.__defineGetter__('remoteAddress', function() {
            return '127.0.0.1';
        });
        req.connection.__defineGetter__('remotePort', function() {
            return port;
        });
        req.connection.__defineGetter__('addressType', function() {
            return 4;
        });
    });
    for (i = 0; i < listeners.length; i++) {
        server.on('request', listeners[i]);
    }

    var callback;
    if (arguments.length > 1 && typeof(arguments[arguments.length - 1]) == 'function') {
        callback = arguments[arguments.length - 1];
    }
    watchServerIdle(server);
    server.once('error', onListenError);
    var lsBindMask;
    var lsBindPath = process.env.LSNODE_BIND_SOCKET
        ? process.env.LSNODE_SOCKET : null;
    if (lsBindPath) {
        // The application owns and binds the unix socket; LiteSpeed connects to
        // it by path. Remove any stale socket from a previous run, and bind
        // under a umask that makes it group-writable (0660) so the web server
        // worker -- which shares the socket's group via the set-gid directory --
        // can connect.
        try { fs.unlinkSync(lsBindPath); } catch (e) {}
        lsBindMask = process.umask(0o117);
    }
    try {
        server.realListen(socketObject, function() {
            if (lsBindPath) {
                // bind() applied the mask above, this covers the socket being
                // created after it was restored, and is a no-op otherwise.
                try { fs.chmodSync(lsBindPath, 0o660); } catch (e) {}
                restoreBindMask();
            }
            // Inherited-fd and app-bind listeners are both reached through
            // LSNODE_SOCKET. Stop if its pathname no longer refers to this
            // listener, regardless of how the listener was obtained.
            if (process.env.LSNODE_SOCKET) {
                watchListeningSocket(process.env.LSNODE_SOCKET,
                                     lsBindPath !== null);
            }
            server.removeListener('error', onListenError);
            if (callback) {
                callback.call(server);
            }
        });
    } catch (err) {
        restoreBindMask();
        throw err;
    }
    // Binding a unix socket finishes inside listen(), so the mask has done its
    // job by the time it returns.  Restore it here rather than from the
    // callback above: node emits 'listening' to the application's own handlers
    // first, and those must not run under our mask.
    restoreBindMask();
    return server;
}
