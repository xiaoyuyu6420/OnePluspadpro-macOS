use strict;
use warnings;
use Fcntl qw(O_RDWR O_NONBLOCK O_NOCTTY);
use Time::HiRes qw(time);

my $classic_cover = @ARGV == 1 && $ARGV[0] eq "--wired-cover-classic";
my $classic = $classic_cover || (@ARGV && $ARGV[0] eq "--classic-peer");
my $direct_cover = @ARGV && $ARGV[0] eq "--direct-cover-public";
die "Expected the physically identified public cover digest\n" if $direct_cover &&
    (@ARGV != 2 || $ARGV[1] !~ /\A[0-9a-f]{64}\z/);
my $detached = @ARGV == 1 && $ARGV[0] eq "--detached-cover";
my $cover_only = $detached || (@ARGV == 1 && $ARGV[0] eq "--wired-cover");
die "Expected the local peer's Bluetooth address\n" if $classic && !$classic_cover &&
    (@ARGV != 2 || $ARGV[1] !~ /\A(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\z/i);
my $require_peer = $classic || $direct_cover || $cover_only;
$SIG{ALRM} = sub { print "HCI version query timed out\n"; exit($require_peer ? 1 : 0) };
alarm 12;
sysopen(my $port, "/dev/cu.BLTH", O_RDWR | O_NONBLOCK | O_NOCTTY)
    or do { print "HCI open errno ", 0+$!, "\n"; exit($require_peer ? 1 : 0) };
my ($bytes, $reports, $mask) = ("", 0, "");
vec($mask, fileno($port), 1) = 1;
sub event {
    for (;;) {
        if (length($bytes)) {
            my $type = ord($bytes);
            die "Unexpected H4 frame\n" unless $type == 4 || $type == 2;
            my $header = $type == 4 ? 3 : 5;
            if (length($bytes) >= $header) {
                my $size = $type == 4 ? ord(substr($bytes,2,1)) : unpack("v",substr($bytes,3,2));
                return substr($bytes,0,$header+$size,"") if length($bytes) >= $header+$size;
            }
        }
        my $ready = $mask;
        return "" unless select($ready,undef,undef,0.4) > 0;
        my $n = sysread($port, my $part, 1024);
        return "" unless defined $n && $n > 0;
        $bytes .= $part;
    }
}
sub send_command {
    my ($op, $args) = @_;
    my $cmd = pack("CvC",1,$op,length($args)).$args;
    my $sent = syswrite($port,$cmd);
    return defined($sent) && $sent == length($cmd);
}
sub command {
    my ($op, $args) = @_;
    return unless send_command($op,$args);
    my $deadline = time + 5;
    while (time < $deadline) {
        my $ev = event();
        next unless length($ev) >= 7 && substr($ev,0,2) eq "\x04\x0e" &&
            unpack("v",substr($ev,4,2)) == $op;
        return substr($ev,6);
    }
    return;
}

# BR/EDR inquiry and a directed name request to a known peer. Do not log
# addresses or names from other inquiry responses. No pairing keys are used.
sub classic_peer {
    my ($peer) = @_;
    my ($repetition, $complete);
    my $inquire = 0x0401;
    send_command($inquire, pack("C5", 0x33, 0x8b, 0x9e, 8, 0)) or die "Inquiry write failed\n";
    my $end = time + 15;
    while (time < $end) {
        my $f = event();
        next unless length($f) >= 4 && ord($f) == 4;
        my ($type, $count) = unpack("xCxC", $f);
        if ($type == 1) {
            die "Inquiry complete status=$count\n" if $count;
            $complete = 1;
            last;
        }
        if ($type == 0x0f && length($f) == 7 && unpack("v", substr($f,5)) == $inquire) {
            die "Inquiry rejected status=$count\n" if $count;
        }
        next unless $count && ($type == 2 || $type == 0x22 || $type == 0x2f);
        my $width = (length($f) - 4) / $count;
        next unless ($type == 0x2f && $count == 1 && $width == 254) ||
                    ($type == 2 && $width == 14) || ($type == 0x22 && ($width == 14 || $width == 15));
        for my $index (0..$count-1) {
            my $offset = 4 + $index * $width;
            $repetition = ord(substr($f,$offset+6,1)) if substr($f,$offset,6) eq $peer;
        }
    }
    unless ($complete) {
        command(0x0402, "");
        die "BR/EDR inquiry did not finish\n";
    }
    die "BR/EDR target was not discovered\n" unless defined $repetition;
    print "BR/EDR inquiry target found\n";
    classic_name($peer, $repetition);
}

sub classic_name {
    my ($peer, $repetition) = @_;
    my $request = 0x0419;
    send_command($request, $peer.pack("CCv", $repetition, 0, 0)) or die "Remote name write failed\n";
    my $end = time + 12;
    while (time < $end) {
        my $f = event();
        next unless length($f) >= 4 && ord($f) == 4;
        my ($type, $status) = unpack("xCxC", $f);
        if ($type == 0x0f && length($f) == 7 && unpack("v", substr($f,5)) == $request) {
            die "Remote name rejected status=$status\n" if $status;
        }
        next unless $type == 7 && length($f) == 258 && substr($f,4,6) eq $peer;
        die "Remote name complete status=$status\n" if $status;
        my $name = substr($f,10);
        $name =~ s/\x00.*\z//s;
        die "Empty remote name\n" unless length($name);
        require Digest::SHA;
        print "BR/EDR directed name sha256=",Digest::SHA::sha256_hex($name),"\n";
        return;
    }
    command(0x041a, $peer);
    die "Remote name request did not finish\n";
}

if ($classic && !$classic_cover) {
    $SIG{ALRM} = sub { die "BR/EDR inquiry window ended\n" };
    alarm 40;
    (my $address = $ARGV[1]) =~ s/://g;
    classic_peer(scalar reverse pack("H*", $address));
    close($port) or die "HCI close: $!";
    exit 0;
}

if ($classic_cover) {
    my $peer = wired_cover();
    die "Wired cover has no published identity\n" unless defined $peer;
    # Without a previous inquiry, use R2 and an invalid clock offset.
    # This addresses only the keyboard identified on the contact connector.
    alarm 18;
    classic_name($peer, 2);
    close($port) or die "HCI close: $!";
    exit 0;
}

sub send_att {
    my ($handle, $att) = @_;
    my $acl = pack("Cvvvv",2,$handle,length($att)+4,length($att),4).$att;
    my $sent = syswrite($port,$acl);
    return defined($sent) && $sent == length($acl);
}

# The driver publishes the real address in wire order on the attached wired HID.
sub wired_cover {
    open my $reg, "-|", "/usr/sbin/ioreg", "-r", "-c", "PadPogoKeyboard", "-d", "1", "-l", "-w", "0"
        or return;
    my @found;
    while (<$reg>) {
        push @found, pack("H*",$1)
            if /"CaihongCoverBluetoothIdentity"\s*=\s*\{.*?"AddressLE"\s*=\s*<([0-9a-f]{12})>/i;
    }
    return unless close($reg) && @found == 1;
    return $found[0];
}

sub detached_cover {
    open my $hid, "-|", "/usr/sbin/ioreg", "-r", "-c", "PadPogoKeyboard", "-d", "1" or return;
    my @attached = grep { /<class PadPogoKeyboard[,>]/ } <$hid>;
    return unless close($hid) && !@attached;
    open my $reg, "-|", "/usr/sbin/ioreg", "-p", "IODeviceTree", "-n", "bluetooth",
        "-r", "-d", "1", "-l", "-w", "0" or return;
    my @found;
    while (<$reg>) {
        push @found, pack("H*",$1)
            if /"CaihongLastContactCoverIdentity"\s*=\s*\{.*?"AddressLE"\s*=\s*<([0-9a-f]{12})>/i;
    }
    return unless close($reg) && @found == 1;
    return $found[0];
}

# Return the advertiser's own address type only for a connectable report
# from the physically identified keyboard. Skip scan responses and anonymous
# or identity-resolved addresses (address privacy needs a real system bond).
sub cover_advertiser {
    my ($ev,$cover) = @_;
    return unless defined($cover) && length($ev)>=5 && substr($ev,0,2) eq "\x04\x3e";
    my ($kind,$count) = unpack("CC",substr($ev,3,2));
    return unless $kind==2 || $kind==13;
    my $at=5;
    for (1..$count) {
        my $extended = $kind==13;
        my $header = $extended ? 24 : 9;
        return if $at+$header>length($ev);
        my $flags = $extended ? unpack("v",substr($ev,$at,2)) : ord(substr($ev,$at,1));
        my $type_at = $at + ($extended ? 2 : 1);
        my $type = ord(substr($ev,$type_at,1));
        my $len = ord(substr($ev,$at+$header-1,1));
        my $next = $at+$header+$len+($extended ? 0 : 1);
        return if $next>length($ev);
        my $connectable = $extended ? (($flags & 9)==1) : ($flags==0 || $flags==1);
        return $type if $type<=1 && $connectable && substr($ev,$type_at+1,6) eq $cover;
        $at=$next;
    }
    return;
}

sub probe_peer {
    my ($label,$peer,$type,$service,$extended) = @_;
    my $op = $extended ? 0x2043 : 0x200d;
    my $params = $extended ? pack("CCCa6Cvv",0,0,$type,$peer,1,48,48)
                           : pack("vvCCa6C",48,48,0,$type,$peer,0);
    return unless send_command($op,$params.pack("v6",24,40,0,200,0,0));
    my ($handle,$connected,$reply,$down,$cancelled,$asked_down) = (undef,0,0,0,0,0);
    my ($remaining,$cid,$sdu) = (0,0,"");
    my ($hid_start,$hid_end);
    my $until = time+12;
    while (1) {
        if (time >= $until) {
            if (!defined($handle) && !$cancelled) {
                last unless send_command(0x200e,"");
                print "LE $label create cancelled after discovery window\n";
                $cancelled=1; $until=time+3;
            } elsif (defined($handle) && !$asked_down) {
                send_command(0x0406,pack("vC",$handle,0x13)); $asked_down=1; $until=time+3;
            } else { last }
        }
        my $f=event();
        next unless length($f);
        if (substr($f,0,2) eq "\x04\x0f" && length($f)==7 && unpack("v",substr($f,5,2))==$op) {
            my $status=ord(substr($f,3,1));
            print "LE $label create status=$status\n";
            last if $status;
        } elsif (substr($f,0,2) eq "\x04\x3e" && length($f)>=22 &&
                 (ord(substr($f,3,1))==1 || ord(substr($f,3,1))==10)) {
            my ($status,$link,$role,$kind,$actual)=unpack("CvCCa6",substr($f,4));
            print "LE $label complete status=$status\n";
            last if $status;
            $handle=$link;
            $connected=($role==0 && $kind==$type && $actual eq $peer) ? 1 : 0;
            # Find By Type Value for the requested standard primary service.
            $until=($connected && !$cancelled && send_att($handle,pack("Cvvvv",6,1,65535,0x2800,$service))) ? time+5 : 0;
        } elsif (defined($handle) && substr($f,0,2) eq "\x04\x05" && length($f)==7 &&
                 unpack("v",substr($f,4,2))==$handle) {
            $down=ord(substr($f,3,1))==0 ? 1 : 0;
            last;
        } elsif ($connected && !$asked_down && ord($f)==2) {
            my $flags=unpack("v",substr($f,1,2));
            next if ($flags & 0xfff)!=$handle;
            my $payload=substr($f,5);
            if ((($flags>>12)&3)==1) {
                next unless $remaining;
            } else {
                next unless length($payload)>=4;
                ($remaining,$cid)=unpack("vv",substr($payload,0,4,"")); $sdu="";
            }
            next if $cid!=4 || length($payload)>$remaining;
            $sdu.=$payload; $remaining-=length($payload);
            next if $remaining || !length($sdu);
            if (ord($sdu)==2 && length($sdu)==3) {
                send_att($handle,pack("Cv",3,23)); # local receive MTU
            } elsif (ord($sdu)==7 && length($sdu)>=5 && (length($sdu)-1)%4==0) {
                my ($start,$end)=unpack("vv",substr($sdu,1));
                $reply=1 if $start>0 && $end>=$start;
                $until=0;
                if ($direct_cover && $reply && !defined($hid_start)) {
                    ($hid_start,$hid_end)=($start,$end);
                    print "LE cover HID primary handles=$start,$end\n";
                    $until=time+3 if send_att($handle,pack("Cvvv",8,$start,$end,0x2a4a));
                }
            } elsif ($direct_cover && defined($hid_start) && ord($sdu)==9 &&
                     length($sdu)==8 && ord(substr($sdu,1,1))==6) {
                my ($attribute,$version,$country,$flags)=unpack("vvCC",substr($sdu,2));
                print "LE cover HID information version=$version country=$country flags=$flags\n"
                    if $attribute>=$hid_start && $attribute<=$hid_end;
                $until=0;
            } elsif ($direct_cover && defined($hid_start) && ord($sdu)==1 &&
                     length($sdu)==5 && ord(substr($sdu,1,1))==8) {
                print "LE cover HID information ATT status=",ord(substr($sdu,4,1)),"\n";
                $until=0;
            } elsif (ord($sdu)==1 && length($sdu)==5 && ord(substr($sdu,1,1))==6) {
                print "LE $label ATT error=",ord(substr($sdu,4,1)),"\n"; $until=0;
            }
        }
    }
    my $field = $service==0x1812 ? "hid_service" : "gap_service";
    print "LE $label link connected=$connected $field=$reply disconnected=$down\n";
    return $connected && $reply && $down;
}
if ($direct_cover) {
    # Use the public address type only after an independent advertisement from
    # this same physical identity confirmed it. Keep addresses out of the log.
    require Digest::SHA;
    my $peer = wired_cover() // detached_cover();
    die "Contact identity changed\n" unless defined($peer) && Digest::SHA::sha256_hex($peer) eq $ARGV[1];
    local $SIG{ALRM}=sub { die "Directed cover discovery timed out\n" };
    alarm 32;
    for my $param ([0x0c01,pack("C*",255,255,251,255,7,248,191,61)],
                   [0x2001,pack("C*",3,18,0,0,0,0,0,0)]) {
        my $status=command(@$param);
        die "WCN7850 did not accept connection event masks\n" unless defined($status) && !ord($status);
    }
    my $matched=probe_peer("cover",$peer,0,0x1812,1);
    close($port) or die "HCI close: $!";
    exit($matched ? 0 : 1);
}
my $ver = command(0x1001,"");
if (defined $ver && length($ver) == 9 && ord($ver) == 0) {
    print "HCI version reply hci=",ord(substr($ver,1,1))," manufacturer=",unpack("v",substr($ver,5,2)),"\n";
    my $local = command(0x1009,"");
    if (defined $local && length($local) == 7 && ord($local) == 0 && eval { require Digest::SHA; 1 }) {
        my $address = reverse substr($local,1);
        print "HCI local address sha256=",Digest::SHA::sha256_hex($address),"\n";
    }
    # Passive LE scan, no connections or peer addresses in the log.
    # This bounded qualification boot owns the exclusive serial port.
    # Enable the LE Meta event and both standard advertising report types.
    my $host = $ARGV[0] // "";
    my $cover = $detached ? detached_cover() : wired_cover();
    die "No matching contact-cover identity for the selected mode\n" if $cover_only && !defined($cover);
    my $events = command(0x0c01,pack("C*",255,255,251,255,7,248,191,61));
    my $cover_type;
    print "LE wired cover identity=", defined($cover) ? 1 : 0, "\n";
    my $le = command(0x2001,pack("C*",3,18,0,0,0,0,0,0));
    my $params = command(0x2041,pack("CCCCvv",0,0,1,0,0x20,0x20));
    my ($enable, $start, $stop) = (0x2042,pack("CCvv",1,0,0,0),pack("CCvv",0,0,0,0));
    if (!defined($params) || ord($params)) {
        $params = command(0x200b,pack("CvvCC",0,0x20,0x20,0,0));
        ($enable,$start,$stop) = (0x200c,chr(1).chr(0),chr(0).chr(0));
    }
    if (defined($events) && !ord($events) && defined($le) && !ord($le) && defined($params) && !ord($params)) {
        my $on = command($enable,$start);
        if (defined $on && ord($on) == 0) {
            alarm 0;
            # The UART backpressure capture deliberately delays its reader.
            # Accessory discovery consumes reports as they arrive.
            sleep 16 unless $cover_only;
            my $until = time + ($cover_only ? 12 : 4);
            while (time < $until) {
                my $ev = event();
                $cover_type //= cover_advertiser($ev,$cover);
                ++$reports if length($ev)>=5 && substr($ev,1,1) eq chr(62) &&
                    (substr($ev,3,1) eq chr(2) || substr($ev,3,1) eq chr(13));
                last if $cover_only && defined $cover_type;
            }
            $SIG{ALRM}=sub {exit}; alarm 5;
            my $off=command($enable,$stop);
            print "LE passive scan reports=$reports stopped=",defined($off) && ord($off)==0 ? 1 : 0,"\n";
            print "LE wired cover connectable=", defined($cover_type) ? 1 : 0, "\n";
            if (defined($cover_type) && defined($off) && !ord($off)) {
                alarm 22;
                my $current = $detached ? detached_cover() : wired_cover();
                probe_peer("cover",$cover,$cover_type,0x1812,$enable==0x2042)
                    if defined($current) && $current eq $cover;
                alarm 0;
            }
            if ($host =~ /\A(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\z/i && defined($off) && !ord($off)) {
                alarm 30;
                $host =~ s/://g;
                probe_peer("host",scalar(reverse pack("H*",$host)),0,0x1800,$enable==0x2042);
                alarm 0;
            }
        } else { print "LE enable status=", defined($on)?ord($on):-1, "\n" }
    } else {
        print "LE setup states=", join(",",map {defined($_)?ord($_):-1} ($events,$le,$params)), "\n";
    }
}
