// Run with osascript -l JavaScript on the OPD2404 macOS desktop.
ObjC.import('CoreGraphics');
ObjC.import('CoreFoundation');
ObjC.import('Foundation');

function modeInfo(mode) {
    return {
        width: Number($.CGDisplayModeGetPixelWidth(mode)),
        height: Number($.CGDisplayModeGetPixelHeight(mode)),
        pointWidth: Number($.CGDisplayModeGetWidth(mode)),
        pointHeight: Number($.CGDisplayModeGetHeight(mode)),
        hz: Math.round(Number($.CGDisplayModeGetRefreshRate(mode)))
    };
}

function matches(info, width, height, hz) {
    return info.width === width && info.height === height && info.hz === hz;
}

function publish(event, values) {
    const line = Object.assign({event, uptime_s: Number($.NSProcessInfo.processInfo.systemUptime)}, values);
    const data = $(JSON.stringify(line) + '\n').dataUsingEncoding($.NSUTF8StringEncoding);
    $.NSFileHandle.fileHandleWithStandardOutput.writeData(data);
}

function applyMode(display, mode) {
    const config = Ref();
    let result = $.CGBeginDisplayConfiguration(config);
    if (result !== 0) throw new Error('CGBeginDisplayConfiguration failed: ' + result);
    result = $.CGConfigureDisplayWithDisplayMode(config[0], display, mode, null);
    if (result !== 0) {
        $.CGCancelDisplayConfiguration(config[0]);
        throw new Error('CGConfigureDisplayWithDisplayMode failed: ' + result);
    }
    const configureForSession = 1;
    result = $.CGCompleteDisplayConfiguration(config[0], configureForSession);
    if (result !== 0) throw new Error('CGCompleteDisplayConfiguration failed: ' + result);
}

function run(args) {
    const action = args[0] || 'probe';
    if (args.length > 1 || !['probe', 'cycle'].includes(action)) {
        throw new Error('Expected probe or cycle');
    }
    const display = $.CGMainDisplayID();
    if (!$.CGDisplayIsBuiltin(display)) throw new Error('The main display is external');
    const active = () => modeInfo($.CGDisplayCopyDisplayMode(display));
    const native = $.CGDisplayCopyDisplayMode(display);
    const modes = $.CGDisplayCopyAllDisplayModes(display, null);
    const choices = [];
    let scaled = null;
    for (let index = 0; index < $.CFArrayGetCount(modes); index++) {
        const mode = ObjC.castRefToObject($.CFArrayGetValueAtIndex(modes, index));
        const info = modeInfo(mode);
        choices.push(info);
        if (!scaled && matches(info, 1600, 1130, 120)) scaled = mode;
    }
    const original = modeInfo(native);
    publish('initial', {mode: original, modes: choices});
    if (action === 'probe') return;
    if (!matches(original, 3000, 2120, 120) || !scaled) {
        throw new Error('Expected native 3000×2120 and an available 1600×1130 mode at 120 Hz');
    }

    try {
        applyMode(display, scaled);
        const selected = active();
        publish('scaled', {mode: selected});
        if (!matches(selected, 1600, 1130, 120)) throw new Error('Scaled mode did not take effect');
        $.NSThread.sleepForTimeInterval(15);
    } finally {
        applyMode(display, native);
        const restored = active();
        publish('restored', {mode: restored});
        if (!matches(restored, 3000, 2120, 120)) throw new Error('Native mode did not restore');
    }
}
