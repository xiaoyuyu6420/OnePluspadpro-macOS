// Read the two console properties used by the OPD2404 physical display sampler.
ObjC.import('Foundation');
ObjC.import('IOKit');

function run(argv) {
    const root = $.IORegistryGetRootEntry(0);
    if (!root) throw Error('Missing IORegistry root');
    function property(key) {
        return ObjC.deepUnwrap($.IORegistryEntryCreateCFProperty(root, $(key), null, 0));
    }
    try {
        for (let attempt = 0; ; ++attempt) {
            const locked = property('IOConsoleLocked');
            const users = property('IOConsoleUsers');
            if (typeof locked !== 'boolean' || !Array.isArray(users))
                throw Error('Missing console state');
            const sessions = users.filter(s => s.kCGSSessionOnConsoleKey && s.kCGSessionLoginDoneKey);
            if (sessions.length > 1) throw Error('Ambiguous console session');
            const unlocked = !locked && sessions.length === 1 && !sessions[0].CGSSessionScreenIsLocked;
            if (unlocked || argv[0] !== 'wait' || attempt === 24)
                return unlocked ? 'unlocked' : 'locked';
            $.NSThread.sleepForTimeInterval(2);
        }
    } finally {
        $.IOObjectRelease(root);
    }
}
