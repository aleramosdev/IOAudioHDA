#!/bin/bash
#
# Report_Infos - IOAudioHDA
# Prints a readable report of what IOAudioHDA found and decided: system,
# controllers, codecs, outputs, input, levels, every jack decoded, the full
# codec graph, and the audio devices macOS shows. The report is also saved
# to the Desktop as IOAudioHDA-Report.txt, ready to post.
# Read-only: it only reads the IORegistry and system information.
#
# Copyright (c) 2026 chris1111. All rights reserved.
#

TMP="$(mktemp -d /tmp/iahda-report.XXXXXX)" || exit 1
trap 'rm -rf "$TMP"' EXIT
OUT="$HOME/Desktop/IOAudioHDA-Report.txt"

# --- System ----------------------------------------------------------------
{
    echo "Date        : $(date '+%Y-%m-%d %H:%M')"
    echo "macOS       : $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
    echo "Model       : $(sysctl -n hw.model 2>/dev/null)"
    echo "CPU         : $(sysctl -n machdep.cpu.brand_string 2>/dev/null)"
    OC="$(nvram 4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:opencore-version 2>/dev/null | awk '{print $2}')"
    if [ -n "$OC" ]; then
        echo "Bootloader  : OpenCore $OC"
    else
        echo "Bootloader  : not OpenCore (Clover or other)"
    fi
    echo "boot-args   : $(sysctl -n kern.bootargs 2>/dev/null)"
} > "$TMP/system.txt"

# --- Loaded audio kexts -----------------------------------------------------
if command -v kmutil >/dev/null 2>&1; then
    kmutil showloaded --list-only 2>/dev/null > "$TMP/kexts.txt"
else
    kextstat 2>/dev/null > "$TMP/kexts.txt"
fi
grep -iE "IOAudioHDA|AppleALC|VoodooHDA|SimpleHDA|HDAUniversal|com\.apple\.driver\.AppleHDA \(" "$TMP/kexts.txt" \
    | sed -E 's/^ *[0-9]+ +[0-9]+ +0x[0-9a-f]+ +0x[0-9a-f]+ +0x[0-9a-f]+ +//; s/ +[A-Fa-f0-9-]{36}.*$//' \
    > "$TMP/audiokexts.txt"

# --- IORegistry and macOS audio devices --------------------------------------
ioreg -a -l -r -c IOAudioHDAController > "$TMP/ioreg.plist" 2>/dev/null
system_profiler SPAudioDataType 2>/dev/null > "$TMP/devices.txt"

# --- Report (JavaScript for Automation, built into macOS) --------------------
cat > "$TMP/report.js" <<'JS'
// @@REPORT_JS_BEGIN@@
const KEYS = {
    state: 'IOAudioHDAState', family: 'IOAudioHDAFamily', controller: 'IOAudioHDAController',
    codecs: 'IOAudioHDACodecs', language: 'IOAudioHDALanguage',
};

function hex(n, width) { return '0x' + (n >>> 0).toString(16).padStart(width || 2, '0'); }
function num(s) { return parseInt(s, 16) >>> 0; }

const VENDORS = {
    0x10ec: 'Realtek', 0x14f1: 'Conexant', 0x111d: 'IDT', 0x8384: 'SigmaTel', 0x1106: 'VIA',
    0x11d4: 'Analog Devices', 0x1013: 'Cirrus Logic', 0x434d: 'C-Media', 0x1002: 'AMD', 0x1022: 'AMD',
    0x8086: 'Intel', 0x10de: 'NVIDIA', 0x17aa: 'Lenovo', 0x1af4: 'QEMU', 0x15ad: 'VMware',
};

function codecName(id) {
    const vendor = (id >>> 16) & 0xffff, device = id & 0xffff;
    const maker = VENDORS[vendor] || 'Unknown vendor';
    if (vendor === 0x10ec && /^[0-9]+$/.test(device.toString(16))) return 'Realtek ALC' + device.toString(16);
    if (vendor === 0x8086 || vendor === 0x1002 || vendor === 0x10de) return maker + ' HDMI/DP audio';
    return maker + ' codec';
}

const CONNECTIVITY = ['Jack', 'None', 'Fixed', 'Jack+Fixed'];
const GROSS = ['External', 'Internal', 'Separate chassis', 'Other'];
const GEOMETRY = ['', 'Rear', 'Front', 'Left', 'Right', 'Top', 'Bottom', 'Special', 'Special', 'Special'];
const DEVICES = ['Line Out', 'Speaker', 'Headphones', 'CD', 'S/PDIF Out', 'Digital Out', 'Modem Line',
                 'Modem Handset', 'Line In', 'AUX', 'Mic In', 'Telephony', 'S/PDIF In', 'Digital In',
                 'Reserved', 'Other'];
const CONNECTORS = ['Unknown', '1/8"', '1/4"', 'ATAPI', 'RCA', 'Optical', 'Other digital', 'Other analog',
                    'DIN', 'XLR', 'RJ-11', 'Combo', '', '', '', 'Other'];
const COLOURS = ['Unknown', 'Black', 'Grey', 'Blue', 'Green', 'Red', 'Orange', 'Yellow', 'Purple', 'Pink',
                 '', '', '', '', 'White', 'Other'];
const TYPES = ['AudioOut', 'AudioIn', 'Mixer', 'Selector', 'Pin', 'Power', 'VolumeKnob', 'BeepGen'];

// "0x14 Pin caps=0x0040018f pincaps=0x0000003e cfg=0x01014010 [Jack LineOut] conn=0x0c,0x0d"
function parseWidget(text) {
    const w = { node: num(text.slice(0, 4)), text: text };
    const field = (name) => { const m = text.match(new RegExp(name + '=(0x[0-9a-fA-F]+)')); return m ? num(m[1]) : 0; };
    w.caps = field('caps'); w.pinCaps = field('pincaps'); w.cfg = field('cfg');
    const type = text.split(' ')[1] || '';
    w.type = type;
    const c = text.match(/conn=([0-9a-fx,]+)/);
    w.conn = c ? c[1].split(',').map(num) : [];
    return w;
}

function location(cfg) {
    const gross = (cfg >>> 28) & 3, geo = (cfg >>> 24) & 0xf;
    const place = GEOMETRY[geo] || 'Special';
    return (gross === 0 ? '' : GROSS[gross] + ' ') + (place || (gross === 0 ? 'External' : ''));
}

function pinCapsText(p) {
    const list = [];
    if (p & (1 << 4)) list.push('out');
    if (p & (1 << 5)) list.push('in');
    if (p & (1 << 3)) list.push('HP');
    if (p & (1 << 2)) list.push('presence');
    if (p & (1 << 1)) list.push('trigger');
    if (p & (1 << 16)) list.push('EAPD');
    if (p & (1 << 6)) list.push('balanced');
    if (p & (0x37 << 8)) list.push('Vref');
    return list.join(' ');
}

function pad(s, n) { s = String(s); return s.length >= n ? s + ' ' : s + ' '.repeat(n - s.length); }

function findAll(node, test, out) {
    if (!node || typeof node !== 'object') return out;
    if (Array.isArray(node)) { node.forEach((n) => findAll(n, test, out)); return out; }
    if (test(node)) out.push(node);
    findAll(node.IORegistryEntryChildren, test, out);
    return out;
}

function fourcc(n) {
    if (typeof n !== 'number') return String(n);
    let s = '';
    for (let i = 3; i >= 0; i--) s += String.fromCharCode((n >>> (i * 8)) & 0xff);
    return s;
}

function engineLines(controller) {
    const lines = [];
    findAll(controller.IORegistryEntryChildren, (n) => n.IOObjectClass === 'IOAudioHDAEngine' || n.IOClass === 'IOAudioHDAEngine', []).forEach((engine) => {
        const streams = findAll(engine.IORegistryEntryChildren, (n) => n.IOAudioStreamDirection !== undefined, []);
        const input = streams.some((s) => s.IOAudioStreamDirection === 1);
        const running = engine.IOAudioEngineState === 1;
        const fmts = engine.IOAudioHDAPCMFormats ? '  [' + engine.IOAudioHDAPCMFormats + ']' : '';
        lines.push('  ' + pad(engine.IOAudioEngineDescription || '?', 32) + pad(input ? 'input' : 'output', 8) +
                   (running ? 'playing' : 'idle') + fmts);
        findAll(engine.IORegistryEntryChildren, (n) => n.IOAudioControlSubType !== undefined, []).forEach((c) => {
            const sub = fourcc(c.IOAudioControlSubType);
            const channel = c.IOAudioControlChannelID === 0 ? 'all' : c.IOAudioControlChannelID === 1 ? 'left'
                          : c.IOAudioControlChannelID === 2 ? 'right' : 'ch ' + c.IOAudioControlChannelID;
            if (sub === 'vlme') {
                lines.push('      volume ' + pad(channel, 6) + c.IOAudioControlValue + ' / ' + c.IOAudioLevelControlMaxValue);
            } else if (sub === 'mute') {
                lines.push('      mute   ' + pad(channel, 6) + (c.IOAudioControlValue ? 'on' : 'off'));
            } else if (c.IOAudioSelectorControlAvailableSelections) {
                const names = c.IOAudioSelectorControlAvailableSelections.map((s) => {
                    const mark = s.IOAudioSelectorControlSelectionValue === c.IOAudioControlValue ? '*' : '';
                    return mark + (s.IOAudioSelectorControlSelectionDescriptionKey || fourcc(s.IOAudioSelectorControlSelectionValue));
                });
                lines.push('      source        ' + names.join(', '));
            }
        });
    });
    return lines;
}

function report(controllers, system, kexts, devices) {
    const L = [];
    L.push('IOAudioHDA Report');
    L.push('=================');
    L.push(system.trim());
    L.push('');
    L.push('Audio kexts loaded');
    L.push('------------------');
    const kextLines = kexts.trim() ? kexts.trim().split('\n') : [];
    if (!kextLines.length) L.push('  none found');
    kextLines.forEach((k) => L.push('  ' + k.trim()));
    const others = kextLines.filter((k) => /AppleALC|VoodooHDA|SimpleHDA|HDAUniversal|com\.apple\.driver\.AppleHDA \(/i.test(k));
    if (others.length) L.push('  WARNING: another audio driver is loaded. Use only one HD Audio driver.');
    L.push('');

    if (!controllers.length) {
        L.push('No IOAudioHDA controller in the IORegistry: the kext is not loaded,');
        L.push('or it is turned off with -iahdaoff.');
    }

    controllers.forEach((c, index) => {
        L.push('Controller ' + (index + 1) + ': ' + (c[KEYS.controller] || '?'));
        L.push('-'.repeat(14 + String(c[KEYS.controller] || '?').length));
        L.push('  State       : ' + (c[KEYS.state] || '?'));
        if (c[KEYS.family]) L.push('  Family      : ' + c[KEYS.family]);
        if (c[KEYS.language]) L.push('  Language    : ' + c[KEYS.language]);
        if (c.IOAudioHDAGraphicsWait) L.push('  Graphics    : ' + c.IOAudioHDAGraphicsWait);
        if (c.IOAudioHDADisplayPowerWait) L.push('  Display power: ' + c.IOAudioHDADisplayPowerWait);
        if (c.IOAudioDeviceManufacturerName) L.push('  Manufacturer: ' + c.IOAudioDeviceManufacturerName);

        const codecs = c[KEYS.codecs] || [];
        codecs.forEach((codec) => {
            const id = num(codec.VendorID || '0');
            const groups = codec.FunctionGroups || [];
            const sub = groups.length && groups[0].SubsystemID ? '  subsystem ' + groups[0].SubsystemID : '';
            L.push('  Codec ' + codec.Address + '     : ' + codecName(id) + ' ' + (codec.VendorID || '') +
                   ' rev ' + (codec.RevisionID || '?') + sub);
        });

        const paths = [
            ['Speakers', 'IOAudioHDASpeakerPath'], ['Headphones', 'IOAudioHDAHeadphonePath'],
            ['Line Out', 'IOAudioHDALineOutPath'], ['Microphone', 'IOAudioHDAMicPath'],
            ['External Mic', 'IOAudioHDAExternalMicPath'], ['Mic jack', 'IOAudioHDAMicJackPath'],
        ].filter((p) => c[p[1]]);
        if (paths.length || c.IOAudioHDAExtraOutputs || c.IOAudioHDAHDMI) {
            L.push('');
            L.push('  Paths');
            paths.forEach((p) => L.push('    ' + pad(p[0], 12) + c[p[1]]));
            if (c.IOAudioHDAIntelHDMI) L.push('    ' + pad('Intel HDMI', 12) + c.IOAudioHDAIntelHDMI);
            if (c.IOAudioHDAHDMI) {
                String(c.IOAudioHDAHDMI).split('; ').forEach((e) => L.push('    ' + pad('HDMI/DP', 12) + e));
            }
            if (c.IOAudioHDAHDMIMirrors) L.push('    ' + pad('HDMI also', 12) + c.IOAudioHDAHDMIMirrors);
            if (c.IOAudioHDADisplayAudio) {
                String(c.IOAudioHDADisplayAudio).split('; ').forEach((e) => L.push('    ' + pad('Display', 12) + e));
            }
            if (c.IOAudioHDAExtraOutputs) {
                String(c.IOAudioHDAExtraOutputs).split('; ').forEach((e) => {
                    const i = e.indexOf(': ');
                    L.push('    ' + pad(e.slice(0, i), 12) + e.slice(i + 2));
                });
            }
        }

        const info = [
            ['Interrupts', 'IOAudioHDAInterrupts'],
            ['Active output', 'IOAudioHDAActiveOutput'], ['Jack detection', 'IOAudioHDAJackDetection'],
            ['Headphones device', 'IOAudioHDAHeadphoneDevice'],
            ['External mic device', 'IOAudioHDAExternalMicDevice'],
            ['Mic boost', 'IOAudioHDAMicBoost'], ['External mic boost', 'IOAudioHDAExternalMicBoost'],
            ['Jacks turned off', 'IOAudioHDAUnusedPinsOff'],
        ].filter((p) => c[p[1]] !== undefined);
        if (info.length) {
            L.push('');
            info.forEach((p) => {
                const v = c[p[1]];
                L.push('  ' + pad(p[0], 19) + ': ' + (v === true ? 'Yes' : v === false ? 'No' : v));
            });
        }

        const amps = Object.keys(c).filter((k) => /^IOAudioHDA.*Volume$/.test(k)).sort();
        if (amps.length) {
            L.push('');
            L.push('  Amplifiers');
            amps.forEach((k) => L.push('    ' + pad(k.replace(/^IOAudioHDA/, ''), 18) + c[k]));
        }

        const engines = engineLines(c);
        if (engines.length) {
            L.push('');
            L.push('  Audio devices of this controller');
            engines.forEach((l) => L.push(l));
        }

        codecs.forEach((codec) => {
            (codec.FunctionGroups || []).forEach((group) => {
                const widgets = (group.Widgets || []).map(parseWidget);
                const pins = widgets.filter((w) => w.type === 'Pin');
                if (pins.length) {
                    L.push('');
                    L.push('  Codec ' + codec.Address + ' jacks (firmware pin configuration)');
                    L.push('    Pin   Config      Connect  Location          Device        Colour   Connector      Assoc Pin caps');
                    pins.forEach((p) => {
                        const cfg = p.cfg;
                        L.push('    ' + pad(hex(p.node), 6) + pad(hex(cfg, 8), 12) +
                               pad(CONNECTIVITY[(cfg >>> 30) & 3], 9) + pad(location(cfg), 18) +
                               pad(DEVICES[(cfg >>> 20) & 0xf], 14) + pad(COLOURS[(cfg >>> 12) & 0xf] || '?', 9) +
                               pad(CONNECTORS[(cfg >>> 16) & 0xf] || '?', 15) +
                               pad(((cfg >>> 4) & 0xf) + '/' + (cfg & 0xf), 6) + pinCapsText(p.pinCaps) +
                               (p.conn.length ? '  <- ' + p.conn.map((n) => hex(n)).join(' ') : ''));
                    });
                }
                if (widgets.length) {
                    L.push('');
                    L.push('  Codec ' + codec.Address + ' graph (node ' + group.Node + ', ' + (group.Type || '?') + ')');
                    widgets.forEach((w) => L.push('    ' + w.text));
                }
            });
        });
        L.push('');
    });

    L.push('Audio devices in macOS');
    L.push('----------------------');
    const deviceText = devices.replace(/^Audio:\s*\n/, '').replace(/^\s*Devices:\s*\n/m, '');
    L.push(deviceText.trim() ? deviceText.replace(/\s+$/, '') : '  none');
    return L.join('\n') + '\n';
}
// @@REPORT_JS_END@@

ObjC.import('Foundation');
function readText(path) {
    const s = $.NSString.stringWithContentsOfFileEncodingError(path, $.NSUTF8StringEncoding, null);
    return s.isNil() ? '' : ObjC.unwrap(s);
}
function run(argv) {
    const dir = argv[0];
    let controllers = [];
    const data = $.NSData.dataWithContentsOfFile(dir + '/ioreg.plist');
    if (!data.isNil() && data.length > 0) {
        const plist = $.NSPropertyListSerialization.propertyListWithDataOptionsFormatError(data, 0, null, null);
        const value = ObjC.deepUnwrap(plist);
        if (Array.isArray(value)) controllers = value;
        else if (value) controllers = [value];
    }
    const text = report(controllers, readText(dir + '/system.txt'), readText(dir + '/audiokexts.txt'),
                        readText(dir + '/devices.txt'));
    $(text).writeToFileAtomicallyEncodingError(dir + '/report.txt', true, $.NSUTF8StringEncoding, null);
    return '';
}
JS

osascript -l JavaScript "$TMP/report.js" "$TMP" >/dev/null || { echo "Report_Infos: the report could not be built."; exit 1; }
cat "$TMP/report.txt"
cp "$TMP/report.txt" "$OUT" && echo "Saved: $OUT"
