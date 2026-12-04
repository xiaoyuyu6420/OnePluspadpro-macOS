# One-shot observation from the temporary diagnostic addon. Capture process
# accounting and Apple service labels; omit command lines and peripheral identities.
set -u
umask 077
/bin/rm -f /Library/LaunchDaemons/org.unixnu.caihong.system-profile-once.plist || exit 1
exec >"/Library/Logs/org.unixnu.caihong.system-profile.log" 2>&1
echo "BOOT $1"
/usr/sbin/sysctl hw.ncpu hw.memsize hw.pagesize kern.sched
/bin/df -k /System/Volumes/Data
/usr/sbin/ioreg -r -c AppleSMC -d 1 |
    /usr/bin/awk '/<class / {n++} END {print "SMC services", n+0}'
# Request radio power through the logged-in user's Bluetooth framework.
(
    /bin/sleep 40
    uid=
    for attempt in 1 2 3 4 5 6 7 8 9 10; do
        uid=$(/bin/ps -A -o uid=,ucomm= | /usr/bin/awk '$2=="Dock" && $1>=501 {print $1;exit}')
        if [ -n "$uid" ] && [ -c /dev/cu.BLTH ]; then break; fi
        /bin/sleep 4
    done
    if [ -n "$uid" ] && [ -c /dev/cu.BLTH ]; then
        # Run in the existing Aqua login session. launchctl asuser followed
        # by sudo lost the session before the preference call returned.
        dir=$(/usr/bin/mktemp -d /private/tmp/caihong-radio.XXXXXXXX) || exit 1
        label="org.unixnu.caihong.bluetooth-power-$1"
        trap '/bin/launchctl bootout "gui/$uid/$label" >/dev/null 2>&1; /bin/rm -rf "$dir"' EXIT
        : >"$dir/result"
        /usr/sbin/chown "$uid" "$dir/result" || exit 1
        /bin/cat >"$dir/request.js" <<'JXA'
ObjC.import("IOBluetooth");
ObjC.bindFunction("IOBluetoothPreferenceGetControllerPowerState", ["int", []]);
ObjC.bindFunction("IOBluetoothPreferenceSetControllerPowerState", ["void", ["int"]]);
console.log("Bluetooth user session entered");
console.log("Bluetooth power call started");
$.IOBluetoothPreferenceSetControllerPowerState(1);
console.log("Bluetooth power call returned");
console.log("Bluetooth preference after=" + $.IOBluetoothPreferenceGetControllerPowerState());
JXA
        /bin/cat >"$dir/job.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>Label</key><string>$label</string>
<key>ProgramArguments</key><array><string>/usr/bin/osascript</string><string>-l</string><string>JavaScript</string><string>$dir/request.js</string></array>
<key>StandardErrorPath</key><string>$dir/result</string>
<key>RunAtLoad</key><true/>
</dict></plist>
PLIST
        /bin/chmod 644 "$dir/job.plist" "$dir/request.js" && /bin/chmod 711 "$dir" || exit 1
        /bin/launchctl bootstrap "gui/$uid" "$dir/job.plist"
        status=$?
        echo "Bluetooth user agent bootstrap=$status"
        if [ "$status" -eq 0 ]; then
            for attempt in $(/usr/bin/jot 20); do
                /usr/bin/grep -q 'Bluetooth preference after=' "$dir/result" && break
                /bin/sleep 2
            done
            /usr/bin/grep -E '^Bluetooth (user session entered|power call (started|returned)|preference after=[0-9]+)$' "$dir/result"
            /bin/launchctl print "gui/$uid/$label" | /usr/bin/awk '/last exit code =|state =/ {print "Bluetooth user agent", $0; if (++n==2) exit}'
        fi
    else
        echo "Bluetooth power request had no desktop session or serial port"
    fi
) &
# Count OS job failures without emitting command lines, paths or user data.
(
    /bin/sleep 150
    /bin/launchctl list | /usr/bin/awk '$2 ~ /^-?[1-9][0-9]*$/ && $3 ~ /^com\.apple\./ {
        n[$2]++; if (n[$2]<=5) print "launch status", $2, $3
    } END {for (s in n) print "launch status count", s, n[s]}'
    /usr/bin/perl -e 'alarm 15; exec @ARGV' /usr/bin/log show --last 90s --info --style ndjson \
        --predicate 'process == "launchd" OR process == "xpcproxy" OR process == "kernel"' 2>/dev/null |
        /usr/bin/perl -MJSON::PP -ne '
            my $r=eval {decode_json($_)}; my $m=$r && $r->{eventMessage}; next unless defined $m;
            for my $reason ("memorystatus", "jetsam", "out of memory", "no space left", "cannot allocate",
                "resource temporarily unavailable", "too many open files", "killed", "throttling", "code signing",
                "permission denied", "posix_spawn", "bootstrap failed", "service exited", "crashed") {
                if (index(lc($m), $reason)>=0) {++$counts{$reason}}
            }
            END {for my $k (sort keys %counts) {print "launch log count $k=$counts{$k}\n"}}'
) &
# Read the public system report independently of the direct HCI query.
(
    /bin/sleep 100
    if [ -x /usr/bin/zprint ]; then
        /usr/bin/perl -e 'alarm 15; exec @ARGV' /usr/bin/zprint |
            /usr/bin/awk '/wired memory/ {wired=1} wired && NF && n++<650 {print "VM category", $0}'
    fi
) &
(
    /bin/sleep 40
    /usr/sbin/system_profiler -timeout 35 SPBluetoothDataType 2>/dev/null | /usr/bin/awk '
        /Bluetooth Controller:/ {controller=1}
        controller && $1=="State:" && ($2=="On" || $2=="Off") {state=$2; exit}
        END {print "System Profiler Bluetooth controller=" controller+0, "state=" (state?state:"unknown")}'
) &
/bin/sleep 12
delays="1 20 20 20"
if [ "${2:-0}" -ge 210 ]; then delays="$delays 30 30"; fi
for delay in $delays; do
    /bin/sleep "$delay"
    echo "SAMPLE $(/bin/date +%s)"
    /bin/ps -A -o pid=,time=,ucomm=
    # xpcproxy takes a launchd service label as argv[1]. Emit only Apple's
    # service labels and counts; discard every other argument and process.
    /bin/ps -A -o ucomm=,args= | /usr/bin/awk '
        $1 == "xpcproxy" && $3 ~ /^com\.apple\.[A-Za-z0-9_.-]+$/ {count[$3]++}
        END {for (label in count) print "XPC service", label, count[label]}'
    /usr/bin/vm_stat
    /usr/sbin/iostat -w 1 -c 2
    /usr/sbin/sysctl vm.swapusage
    /usr/sbin/sysctl kern.memorystatus_vm_pressure_level kern.memorystatus_level 2>/dev/null
    if [ -c /dev/cu.BLTH ]; then
        echo 'BLTH present'
        /usr/sbin/ioreg -r -c IOBluetoothHCIController -d 1 | /usr/bin/awk '/<class / {n++} END {print "OS Bluetooth HCI controllers", n+0}'
    fi
    echo END
done
# Inspect the native transport selection before the direct HCI observer opens it.
/usr/sbin/system_profiler -timeout 12 SPBluetoothDataType 2>/dev/null | /usr/bin/awk '
    /Bluetooth Controller:/ {controller=1}
    controller && /Connected:|Not Connected:|Devices:/ {exit}
    controller && $1=="State:" && ($2=="On" || $2=="Off") {print "Bluetooth late system power=" $2}
    controller && $1=="Transport:" && ($2=="UART" || $2=="USB" || $2=="PCIe") {print "Bluetooth system transport=" $2}'
for plane in IODeviceTree IOService; do
    /usr/sbin/ioreg -p "$plane" -r -n bluetooth -l -w 0 |
        /usr/bin/awk -v plane="$plane" '/"transport-encoding" = <[a-fA-F0-9]+>/ {
            s=$0; sub(/^.*</,"",s); sub(/>.*/,"",s); if(length(s)==8) print "Bluetooth " plane " encoding=" s
        }'
done
btpids=$(/bin/ps -A -o pid=,ucomm= | /usr/bin/awk '$2=="bluetoothd" || $2=="BlueTool" {printf "%s%s",sep,$1;sep=","}')
if [ -n "$btpids" ] && [ -x /usr/sbin/lsof ]; then
    /usr/bin/perl -e 'alarm 5; exec @ARGV' /usr/sbin/lsof -nP -a -p "$btpids" -Fc /dev/cu.BLTH 2>/dev/null |
        /usr/bin/awk '/^c(bluetoothd|BlueTool)$/ {print "Bluetooth serial owner=" substr($0,2)}'
fi
# Use the system's libSMC as a normal read-only client of the board gauge.
/bin/ps -A -o uid=,ucomm= | /usr/bin/awk '$2 == "PerfPowerService" {print "PerfPower UID", $1}'
/usr/sbin/ioreg -r -c AppleSMC -l -w 0 |
    /usr/bin/awk '/IOUserClientCreator/ && /PerfPowerService/ {n++} END {print "PerfPower open SMC clients",n+0}'
if [ -x /usr/bin/ruby ]; then
    /usr/bin/perl -e 'alarm 10; exec @ARGV' /usr/bin/ruby -rfiddle -e '
        lib = Fiddle.dlopen("/usr/lib/libSMC.dylib")
        ptype, int = Fiddle::TYPE_VOIDP, Fiddle::TYPE_INT
        fn = ->(name, args, result) { Fiddle::Function.new(lib[name], args, result) }
        conn = fn.call("SMCOpenConnectionWithDefaultService", [], ptype).call
        abort "SMC connection unavailable" if conn.to_i.zero?
        begin
            read = fn.call("SMCReadKeyWithKnownSize", [ptype, int, int, ptype], int)
            index = fn.call("SMCGetKeyFromIndex", [ptype, int, ptype], int)
            bytes = Fiddle::Pointer.malloc(4)
            keys = %w[#KEY B0AV CHCE]
            ordered = keys.each_with_index.all? do |key, i|
                index.call(conn, i, bytes).zero? && bytes[0,4].unpack1("L") == key.unpack1("N")
            end
            puts "SMC finite keys=#{ordered} end=#{index.call(conn, keys.size, bytes)}"
            [["#KEY",4,"N"],["B0AV",2,"v"],["CHCE",1,"C"]].each do |key,n,fmt|
                rv = read.call(conn, key.unpack1("N"), n, bytes)
                puts "SMC #{key} value=#{bytes[0,n].unpack1(fmt)}" if rv.zero?
            end
        ensure
            fn.call("SMCCloseConnection", [ptype], int).call(conn)
        end'
fi
# Query the public HCI serial node only after CPU accounting has finished.
# Its exclusive open leaves an active OS client in control of the port.
if [ -c /dev/cu.BLTH ] && [ -x /usr/bin/perl ]; then
    /usr/bin/perl -e "$3" "${4:-}"
    echo -n "System Bluetooth power preference "
    /usr/bin/defaults read /Library/Preferences/com.apple.Bluetooth ControllerPowerState 2>/dev/null || echo "unset"
    /usr/bin/perl -e 'alarm 12; exec @ARGV' /usr/bin/osascript -l JavaScript -e '
        ObjC.import("IOBluetooth");
        var controller = $.IOBluetoothHostController.defaultController;
        "Bluetooth framework power " + (controller.isNil() ? "absent" : Number(controller.powerState));
    ' 2>/dev/null

fi
# The optional decoder-lifetime build emits three fixed counter thresholds.
/usr/bin/perl -e 'alarm 12; exec @ARGV' /usr/bin/log show --last 5m --style ndjson \
    --predicate 'process == "WindowServer" AND eventMessage BEGINSWITH "caihong "' 2>/dev/null |
    /usr/bin/perl -MJSON::PP -ne 'my $r=eval {decode_json($_)};
        my $m=$r && $r->{eventMessage}; next unless defined $m;
        print "Video surface completions $1\n" if $m =~ /^caihong completed video surface uses: (\d+)$/;
        print "Large surface n=$1 format=$2 planes=$3 kib=$4\n"
            if $m =~ /^caihong large surface: n=(\d+) format=([0-9a-fA-F]{8}) planes=(\d+) kib=(\d+)$/'
# Keep the system logger's static format strings. Runtime arguments, including
# peripheral names and addresses, never enter the diagnostic record.
/usr/bin/perl -e 'alarm 14; exec @ARGV' /usr/bin/log show --last 5m --info --style ndjson \
    --predicate 'process == "bluetoothd" OR process == "BlueTool"' 2>/dev/null |
    /usr/bin/perl -MJSON::PP -ne '
        my $row = eval { decode_json($_) };
        my $template = $row && $row->{formatString};
        my ($process) = ($row && $row->{processImagePath} || "") =~ m{/(bluetoothd|BlueTool)$};
        $process ||= "unknown";
        if (!defined $template && $row && defined $row->{eventMessage}) {
            my $message = $row->{eventMessage};
            for my $marker ("transport", "controller", "UART", "power", "firmware", "chipset", "BlueTool", "not supported", "timed out") {
                ++$seen{"$process message contains $marker"} if index(lc($message), lc($marker)) >= 0;
            }
        }
        next unless defined $template && $template =~ /transport|controller|UART|chipset|BlueTool|firmware/i;
        next if length($template)>240;
        ++$seen{"$process $template"};
        END { for my $k (sort { $seen{$b}<=>$seen{$a} } keys %seen) { print "BT log [$seen{$k}] $k\n" } }'
# Capture this system service's hot functions after all benchmark samples.
daemon=$(/bin/ps -A -o pid=,ucomm= | /usr/bin/awk '$2=="PerfPowerService" {print $1; exit}')
if [ -n "$daemon" ]; then
    tmp=$(/usr/bin/mktemp /private/var/tmp/caihong-sample.XXXXXX) || exit
    /usr/bin/perl -e 'alarm 10; exec @ARGV' /usr/bin/sample "$daemon" 2 10 -file "$tmp" >/dev/null 2>&1
    /usr/bin/awk '/PLSMCMetricsAgent|SMCGetKeyFromIndex|SMCGetKeyCount/ && !active && names++<24 {
            gsub(/0x[0-9a-fA-F]+/,"[address]"); print "PerfPower enumeration", $0}
        /Sort by top of stack/ {active=1;next} /Binary Images/ {exit}
        active && NF && n<24 {gsub(/0x[0-9a-fA-F]+/,"[address]");print "PerfPower hot", $0;n++}' "$tmp"
    /bin/rm -f "$tmp"
fi
