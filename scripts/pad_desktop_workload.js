// An isolated AppKit workload for osascript -l JavaScript on the tablet.
ObjC.import('AppKit');
ObjC.import('Foundation');

const uptime = () => Number($.NSProcessInfo.processInfo.systemUptime);

function publish(event, workload, values) {
    const record = Object.assign({event, workload, uptime_s: uptime()}, values);
    const data = $(JSON.stringify(record) + '\n').dataUsingEncoding($.NSUTF8StringEncoding);
    $.NSFileHandle.fileHandleWithStandardOutput.writeData(data);
}

function run(args) {
    const workload = args[0];
    if (args.length !== 1 || !['scroll', 'drag'].includes(workload)) {
        throw new Error('Expected scroll or drag');
    }

    const app = $.NSApplication.sharedApplication;
    app.setActivationPolicy($.NSApplicationActivationPolicyRegular);
    app.finishLaunching;

    const bounds = $.NSMakeRect(0, 0, 900, 620);
    const styles = $.NSWindowStyleMaskTitled | $.NSWindowStyleMaskClosable;
    const win = $.NSWindow.alloc.initWithContentRectStyleMaskBackingDefer(bounds, styles, $.NSBackingStoreBuffered, false);
    win.releasedWhenClosed = false;
    win.title = 'Pad Pro desktop workload';
    const scroll = $.NSScrollView.alloc.initWithFrame(bounds);
    scroll.hasVerticalScroller = true;
    const rows = Array.from({length: 800}, (_, i) =>
        String(i + 1).padStart(4, '0') + '  const row = buildDesktopFrame(layout, sample, display);');
    const document = $.NSTextView.alloc.initWithFrame($.NSMakeRect(0, 0, 879, 20000));
    document.editable = false;
    document.font = $.NSFont.userFixedPitchFontOfSize(14);
    document.string = rows.join('\n');
    scroll.documentView = document;
    win.contentView = scroll;
    win.center;

    try {
        win.makeKeyAndOrderFront(null);
        app.activateIgnoringOtherApps(true);
        const loop = $.NSRunLoop.currentRunLoop;
        loop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(2));
        if (!win.visible) throw new Error('The workload window is not visible');
        const origin = win.frame.origin;
        const clip = scroll.contentView;
        const duration = 30;
        const rate = 120;
        const start = uptime();
        let updates = 0;
        publish('start', workload, {duration_s: duration, requested_hz: rate});
        for (let index = 0; index < duration * rate; index++) {
            const wait = start + index / rate - uptime();
            if (wait < -1 / rate) continue;
            if (wait > 0) loop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(wait));
            const phase = Math.PI * index / rate;
            if (workload === 'drag') {
                win.setFrameOrigin($.NSMakePoint(origin.x + 180 * Math.sin(phase), origin.y + 68 * Math.sin(phase / 2)));
            } else {
                clip.scrollToPoint($.NSMakePoint(0, 1080 * (1 - Math.cos(phase))));
                scroll.reflectScrolledClipView(clip);
            }
            updates++;
        }
        publish('end', workload, {duration_s: uptime() - start, updates});
    } finally {
        win.close;
    }
}
