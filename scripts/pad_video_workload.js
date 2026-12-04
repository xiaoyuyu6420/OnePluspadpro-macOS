// Play a fixed local clip on the OPD2404 console using the system media framework.
ObjC.import('AppKit');
ObjC.import('AVFoundation');
ObjC.import('AVKit');

function run(args) {
    const [filename, duration] = args;
    const seconds = Number(duration);
    if (args.length !== 2 || !filename.startsWith('/') ||
        !Number.isInteger(seconds) || seconds < 15 || seconds > 360) {
        throw new Error('Expected an absolute local clip path and 15 to 360 seconds');
    }
    const url = $.NSURL.fileURLWithPath(filename);
    if (!$.NSFileManager.defaultManager.isReadableFileAtPath(filename)) {
        throw new Error('The local clip is unavailable');
    }
    const app = $.NSApplication.sharedApplication;
    app.setActivationPolicy($.NSApplicationActivationPolicyRegular);
    app.finishLaunching;
    const bounds = $.NSMakeRect(0, 0, 960, 540);
    const win = $.NSWindow.alloc.initWithContentRectStyleMaskBackingDefer(
        bounds, $.NSWindowStyleMaskTitled | $.NSWindowStyleMaskClosable, $.NSBackingStoreBuffered, false);
    win.releasedWhenClosed = false;
    win.title = 'Pad Pro offline video workload';
    const item = $.NSClassFromString('AVPlayerItem').playerItemWithURL(url);
    const player = $.NSClassFromString('AVQueuePlayer').alloc.init;
    const looper = $.NSClassFromString('AVPlayerLooper').playerLooperWithPlayerTemplateItem(player, item);
    const layer = $.NSClassFromString('AVPlayerLayer').playerLayerWithPlayer(player);
    layer.frame = bounds;
    win.contentView.wantsLayer = true;
    win.contentView.layer.addSublayer(layer);
    win.center;

    const loop = $.NSRunLoop.currentRunLoop;
    try {
        win.makeKeyAndOrderFront(null);
        app.activateIgnoringOtherApps(true);
        player.play;
        for (let i = 0; i < 8 && Number(player.timeControlStatus) !== 2; i++) {
            loop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(0.5));
        }
        if (!win.visible || Number(player.timeControlStatus) !== 2) {
            throw new Error('The offline video did not start');
        }
        const start = Number($.NSProcessInfo.processInfo.systemUptime);
        loop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(seconds));
        if (Number(player.timeControlStatus) !== 2) throw new Error('Playback stopped in the observation window');
        return JSON.stringify({workload: 'offline-video', start_s: start,
                               end_s: Number($.NSProcessInfo.processInfo.systemUptime)});
    } finally {
        player.pause;
        looper.disableLooping;
        win.close;
    }
}
