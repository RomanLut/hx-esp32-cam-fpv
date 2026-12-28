// Device test suite for the headset GS with an OpenIPC camera and an esp32-cam-fpv air
// unit (see README.md). Drives the running app through its MCP server over adb and
// checks the results in its snapshots.
//
//   node tests/device/gs_device_tests.js [--serial IP:PORT] [--adb PATH]
//        [--firmware wfb|apfpv] [--camera HOST] [--telemetry-port PORT] [--no-camera]
//        [--package NAME] [--activity NAME] [--only a,b] [--list]
// --firmware names the OpenIPC camera's firmware: wfb (wfb-ng, "OpenIPC WFB-ng" mode,
// the default) or apfpv (WiFi access point, "OpenIPC APFPV" mode). Tests written for the
// other firmware are skipped.
// --no-camera skips the tests that inject telemetry into the camera over the LAN.
// Before the tests the suite waits up to 2 minutes for video from each camera they need
// (the OpenIPC camera, the esp32-cam-fpv air unit); one that does not show up ends the
// run with exit code 2 and a request to start it, without running any test.
'use strict';

const dgram = require('dgram');
const { Adb, Gs, sleep } = require('./gs_device.js');

//===================================================================================
//===================================================================================
// Command line options with their defaults.
function parseOptions(argv)
{
    const options = {
        adb: process.env.ADB || 'adb',
        serial: process.env.ANDROID_SERIAL || '',
        camera: '192.168.1.10',
        telemetryPort: 14551,
        packageName: 'com.esp32camfpv.gogs',
        activity: '.MainActivity',
        firmware: 'wfb',
        only: null,
        noCamera: false,
        list: false,
    };
    for (let i = 0; i < argv.length; i++)
    {
        const arg = argv[i];
        const next = () => argv[++i];
        if (arg === '--adb') options.adb = next();
        else if (arg === '--serial') options.serial = next();
        else if (arg === '--camera') options.camera = next();
        else if (arg === '--firmware') options.firmware = next();
        else if (arg === '--telemetry-port') options.telemetryPort = Number(next());
        else if (arg === '--package') options.packageName = next();
        else if (arg === '--activity') options.activity = next();
        else if (arg === '--only') options.only = next().split(',');
        else if (arg === '--list') options.list = true;
        else if (arg === '--no-camera') options.noCamera = true;
        else throw new Error(`unknown option ${arg}`);
    }
    if (!OPENIPC_MODES[options.firmware])
    {
        throw new Error(`unknown firmware ${options.firmware} (wfb or apfpv)`);
    }
    return options;
}

//===================================================================================
//===================================================================================
// Throws message as a test failure unless condition holds.
function assert(condition, message)
{
    if (!condition)
    {
        throw new Error(message);
    }
}

//===================================================================================
//===================================================================================
// Telemetry frames injected into the camera's telemetry wfb_tx (UDP input of radio port
// 0x10), the stream the GS decodes for the OSD.
class TelemetryInjector
{
    constructor(host, port)
    {
        this.host = host;
        this.port = port;
        this.sequence = 0;
    }

    static msp(code, payload)
    {
        const body = Buffer.from(payload);
        const out = Buffer.alloc(6 + body.length);
        out.write('$M>', 0, 'ascii');
        out[3] = body.length;
        out[4] = code;
        body.copy(out, 5);
        let checksum = out[3] ^ out[4];
        for (const b of body)
        {
            checksum ^= b;
        }
        out[5 + body.length] = checksum;
        return out;
    }

    // One MSP DisplayPort screen: clear, strings, draw.
    static mspScreen(strings)
    {
        const frames = [TelemetryInjector.msp(182, [2])];
        for (const [row, col, text] of strings)
        {
            frames.push(TelemetryInjector.msp(182, [3, row, col, 0, ...Buffer.from(text, 'ascii')]));
        }
        frames.push(TelemetryInjector.msp(182, [4]));
        return Buffer.concat(frames);
    }

    mavlink(msgid, crcExtra, payload)
    {
        const out = Buffer.alloc(8 + payload.length);
        out[0] = 0xfe;
        out[1] = payload.length;
        out[2] = this.sequence++ & 0xff;
        out[3] = 1;
        out[4] = 1;
        out[5] = msgid;
        payload.copy(out, 6);
        let crc = 0xffff;
        const accumulate = (b) =>
        {
            let tmp = (b ^ (crc & 0xff)) & 0xff;
            tmp = (tmp ^ (tmp << 4)) & 0xff;
            crc = ((crc >> 8) ^ (tmp << 8) ^ (tmp << 3) ^ (tmp >> 4)) & 0xffff;
        };
        for (let i = 1; i < 6 + payload.length; i++)
        {
            accumulate(out[i]);
        }
        accumulate(crcExtra);
        out.writeUInt16LE(crc, 6 + payload.length);
        return out;
    }

    // HEARTBEAT, SYS_STATUS, GPS_RAW_INT, GLOBAL_POSITION_INT and VFR_HUD of an armed copter.
    mavlinkBurst()
    {
        const heartbeat = Buffer.alloc(9);
        heartbeat[4] = 2;
        heartbeat[5] = 3;
        heartbeat[6] = 0x80;
        heartbeat[8] = 3;
        const sys = Buffer.alloc(31);
        sys.writeUInt16LE(16400, 14);
        sys.writeInt16LE(1230, 16);
        sys.writeInt8(77, 30);
        const gps = Buffer.alloc(30);
        gps.writeInt32LE(504500000, 8);
        gps.writeInt32LE(305200000, 12);
        gps[28] = 3;
        gps[29] = 14;
        const position = Buffer.alloc(28);
        position.writeInt32LE(123400, 16);
        const hud = Buffer.alloc(20);
        hud.writeFloatLE(15.5, 4);
        hud.writeFloatLE(1.2, 12);
        hud.writeInt16LE(270, 16);
        hud.writeUInt16LE(42, 18);
        return Buffer.concat([
            this.mavlink(0, 50, heartbeat),
            this.mavlink(1, 124, sys),
            this.mavlink(24, 24, gps),
            this.mavlink(33, 104, position),
            this.mavlink(74, 20, hud),
        ]);
    }

    // Sends makeDatagram() every 100 ms until stop() is called.
    start(makeDatagram)
    {
        this.stop();
        this.socket = dgram.createSocket('udp4');
        this.timer = setInterval(() => this.socket.send(makeDatagram(), this.port, this.host), 100);
    }

    stop()
    {
        if (this.timer)
        {
            clearInterval(this.timer);
            this.timer = null;
        }
        if (this.socket)
        {
            this.socket.close();
            this.socket = null;
        }
    }
}

//===================================================================================
//===================================================================================
// Shared steps of the test cases.
class Steps
{
    constructor(gs, adb, options)
    {
        this.gs = gs;
        this.adb = adb;
        this.options = options;
    }

    // Selects a transport mode in Search & Connect -> Mode and waits for it.
    async setMode(label)
    {
        const snapshot = await this.gs.snapshot();
        if (snapshot.transport_kind === label)
        {
            return;
        }
        await this.gs.goto('Search & Connect', 'Mode');
        await this.gs.enter(label);
        await this.gs.closeMenu();
        await this.gs.waitFor(`transport ${label}`, async () => (await this.gs.snapshot()).transport_kind === label, 10000);
    }

    // Re-initialises a transport (telemetry protocol detection starts over).
    async reselectMode(label, other)
    {
        await this.setMode(other);
        await this.setMode(label);
    }

    // Rewrites a [section] key=value entry of the app's settings file with the app
    // stopped (it saves its settings while running); the entry must exist unless add is
    // set (then a missing entry, or section, is added).
    async setSettingsValueStopped(section, key, value, add = false)
    {
        this.adb.run(['shell', 'am', 'force-stop', this.options.packageName]);
        await this.gs.waitFor('app stopped', async () => this.adb.pidOf(this.options.packageName) === '', 10000, 250);
        const text = this.adb.run(['shell', 'run-as', this.options.packageName, 'cat', 'files/gs.ini']);
        let current = '';
        let found = false;
        const lines = text.split(/\r?\n/).map((raw) =>
        {
            const line = raw.trim();
            const header = /^\[(.+)\]$/.exec(line);
            if (header)
            {
                current = header[1];
            }
            else if (current === section && line.startsWith(`${key}=`))
            {
                found = true;
                return `${key}=${value}`;
            }
            return raw;
        });
        if (!found && add)
        {
            const header = lines.findIndex((raw) => raw.trim() === `[${section}]`);
            if (header >= 0)
            {
                lines.splice(header + 1, 0, `${key}=${value}`);
            }
            else
            {
                lines.push(`[${section}]`, `${key}=${value}`);
            }
            found = true;
        }
        assert(found, `[${section}] ${key} is not in gs.ini`);
        // adb shell joins its arguments into one remote command line: the new file goes
        // over base64 so no character of it needs quoting.
        const encoded = Buffer.from(lines.join('\n')).toString('base64');
        this.adb.run(['shell', `run-as ${this.options.packageName} sh -c "echo ${encoded} | base64 -d > files/gs.ini"`]);
        assert(this.settingsValue(section, key) === String(value), `[${section}] ${key} was not rewritten`);
    }

    // The camera's video settings (snapshot openipc_camera_settings).
    async cameraSettings()
    {
        return (await this.gs.snapshot()).openipc_camera_settings || {};
    }

    // Waits until the camera settings leave Loading / Saving and returns them.
    async waitCameraSettled(timeoutMs = 30000)
    {
        return await this.gs.waitFor('camera settings', async () =>
        {
            const settings = await this.cameraSettings();
            return settings.state === 'loading' || settings.state === 'saving' ? null : settings;
        }, timeoutMs, 500);
    }

    // Types text on the menu's on-screen keyboard (MenuKeyboard: keys walked column by
    // column with DOWN / UP, typed with RIGHT, Aa switches the character set), starting
    // from its first key, as the volume buttons would.
    async typeOnKeyboard(text)
    {
        const rows = 4;
        const keyCount = 11 * rows;
        const lower = ['1234567890', 'qwertyuiop', 'asdfghjkl-', 'zxcvbnm._@'];
        const upper = ['!#$%&*()+=', 'QWERTYUIOP', 'ASDFGHJKL_', 'ZXCVBNM,:/'];
        const shiftKey = 10 * rows;
        const spaceKey = 10 * rows + 1;
        let index = 0;
        let shifted = false;
        const keys = [];
        const moveTo = (target) =>
        {
            const forward = (target - index + keyCount) % keyCount;
            const back = (index - target + keyCount) % keyCount;
            for (let i = 0; i < Math.min(forward, back); i++)
            {
                keys.push(forward <= back ? 'DOWN' : 'UP');
            }
            index = target;
        };
        const find = (set, c) =>
        {
            const row = set.findIndex((r) => r.includes(c));
            return row < 0 ? -1 : set[row].indexOf(c) * rows + row;
        };
        for (const c of text)
        {
            let target = c === ' ' ? spaceKey : find(shifted ? upper : lower, c);
            if (target < 0)
            {
                assert(find(shifted ? lower : upper, c) >= 0, `"${c}" is not on the keyboard`);
                moveTo(shiftKey);
                keys.push('RIGHT');
                shifted = !shifted;
                target = find(shifted ? upper : lower, c);
            }
            moveTo(target);
            keys.push('RIGHT');
        }
        await this.gs.keys(...keys);
    }

    // The rows of the OpenIPC Statistics overlay (snapshot openipc_stats: name -> value).
    async openIpcStats()
    {
        return (await this.gs.snapshot()).openipc_stats || {};
    }

    // A counter row of the Statistics overlay as a number (NaN when missing).
    static statsCount(stats, name)
    {
        return Number(stats[name]);
    }

    // The APFPV join state of the Statistics rows as {key, channel}; null while the GS is
    // not joined.
    static apfpvJoined(stats)
    {
        const key = /^ap_[0-9a-f]{12}$/.test(stats.Camera || '') ? stats.Camera : '';
        const channel = /^\d+$/.test(stats.Channel || '') ? Number(stats.Channel) : 0;
        return key && channel ? { key, channel } : null;
    }

    // Waits until the APFPV station has joined the camera on channel (any channel when
    // it is 0) and returns the joined status.
    async waitApfpvJoined(channel = 0, timeoutMs = 45000)
    {
        return await this.gs.waitFor(`APFPV joined${channel ? ` on channel ${channel}` : ''}`, async () =>
        {
            const joined = Steps.apfpvJoined(await this.openIpcStats());
            return joined && (!channel || joined.channel === channel) ? joined : null;
        }, timeoutMs, 1000);
    }

    // The OpenIPC video of the Statistics rows (Video "H265 1920x1080", FPS, Bitrate
    // "11.2 Mbit/s"); null before the first picture.
    async openIpcVideo()
    {
        const stats = await this.openIpcStats();
        const format = /^(H26[45]) (\d+)x(\d+)$/.exec(stats.Video || '');
        const bitrate = /^([\d.]+) Mbit\/s$/.exec(stats.Bitrate || '');
        if (!format || !bitrate)
        {
            return null;
        }
        return { codec: format[1], width: Number(format[2]), height: Number(format[3]), fps: Number(stats.FPS), mbit: Number(bitrate[1]) };
    }

    // Waits until the snapshot's video counter (openipc_decoded_frames or
    // external_frames_shown) grew by count. The decoder counter starts over with each
    // decoder, so a smaller value moves the baseline down instead of failing.
    async waitVideoCounter(name, count = 20, timeoutMs = 15000)
    {
        let base = (await this.gs.snapshot()).video[name];
        return this.gs.waitFor(`${name} +${count}`, async () =>
        {
            const value = (await this.gs.snapshot()).video[name];
            if (value < base)
            {
                base = value;
            }
            return value >= base + count ? value : null;
        }, timeoutMs, 500);
    }

    // Waits until OpenIPC video runs at a usable frame rate and is decoded and drawn (the
    // decoder outputs pictures and the renderer latches them). The status lines are read
    // from the main menu, which is captured only while it is drawn, so the menu stays
    // open while polling; it is closed again afterwards.
    async waitOpenIpcVideo(timeoutMs = 25000)
    {
        const video = await this.gs.waitFor('OpenIPC video', async () =>
        {
            const v = await this.openIpcVideo();
            return v && v.fps >= 20 && v.width > 0 ? v : null;
        }, timeoutMs, 1000);
        await this.waitVideoCounter('openipc_decoded_frames');
        await this.waitVideoCounter('external_frames_shown');
        return video;
    }

    // Waits until RAW mode receives frames from the air unit. The completed-frame counts
    // (received + FEC-restored) are per-period statistics, so they must be positive in
    // three different stats periods (the packet counters changed: not one frozen
    // snapshot read again) spread over at least two seconds.
    async waitRawVideo(timeoutMs = 25000)
    {
        const seen = [];
        let last = '';
        return this.gs.waitFor('RAW video frames', async () =>
        {
            const stats = (await this.gs.snapshot()).ground_stats;
            const frames = stats.received_completed_frames + stats.restored_completed_frames;
            const period = `${stats.rx_packets_interface_0}/${stats.rx_packets_interface_1}/${stats.unique_packets}/${stats.last_packet_order_index}`;
            if (frames === 0)
            {
                // A period without frames: the three must be consecutive.
                seen.length = 0;
            }
            else if (period !== last)
            {
                seen.push(Date.now());
                last = period;
            }
            return seen.length >= 3 && seen[seen.length - 1] - seen[0] >= 2000 ? stats : null;
        }, timeoutMs, 1000);
    }

    async osdRows()
    {
        return (await this.gs.snapshot()).flight_osd.rows;
    }

    // Text at row/col of the flight OSD grid (from the snapshot's "rNN: text" rows).
    static osdText(rows, row, col, length)
    {
        const prefix = `r${String(row).padStart(2, '0')}: `;
        const line = rows.find((r) => r.startsWith(prefix));
        return line ? line.slice(prefix.length).slice(col, col + length) : '';
    }

    // Position of an element on the Mavlink Elements page ("Voltage: 1,17..." -> {x: 1, y: 17}); the
    // item is selected first because a long page only shows a scrolled window of items.
    async elementPosition(label)
    {
        const menu = await this.gs.select(label);
        const value = Gs.value(menu, label);
        const match = value ? /^(\d+),(\d+)/.exec(value) : null;
        if (!match)
        {
            throw new Error(`no position for ${label}: ${value}`);
        }
        return { x: Number(match[1]), y: Number(match[2]) };
    }

    // Waits on the open OSD page until its "Telemetry:" status shows protocol; the error
    // carries the last page lines (status lines below a long item list may be scrolled
    // out of the capture).
    async waitTelemetryProtocol(protocol, timeoutMs = 15000)
    {
        let page = null;
        try
        {
            await this.gs.waitFor(`${protocol} protocol`, async () =>
            {
                page = await this.gs.menu();
                return Gs.value(page, 'Telemetry') === protocol;
            }, timeoutMs);
        }
        catch (err)
        {
            throw new Error(`${err.message}; OSD page: ${JSON.stringify(page && page.lines)}`);
        }
    }

    // Leaves the GS in a known state after a failed test: calibration cancelled (LEFT),
    // playback stopped (ENTER stops it and opens the Playback list; G is ignored while a
    // file plays), recording stopped (G; the suite does not start while one runs, so it
    // is the suite's) and no menu open. Throws when a step does not take effect.
    async recover()
    {
        if ((await this.gs.snapshot()).calibration.active)
        {
            await this.gs.key('LEFT');
            await this.gs.waitFor('calibration cancelled', async () => !(await this.gs.snapshot()).calibration.active, 5000, 250);
        }
        // Playback and recording keys work only with the menu closed.
        await this.gs.closeMenu();
        if ((await this.gs.snapshot()).playback.active)
        {
            await this.gs.key('ENTER');
            await this.gs.waitFor('playback stopped', async () => !(await this.gs.snapshot()).playback.active, 5000, 250);
            await this.gs.closeMenu();
        }
        if ((await this.gs.snapshot()).recording)
        {
            await this.gs.key('G');
            await this.gs.waitFor('recording stopped', async () => !(await this.gs.snapshot()).recording, 5000, 250);
        }
    }

    // Copies the app's settings file aside before the run (restoreSettings() puts it
    // back), so layout, fonts, channels, lens profile and mode end as they were. A copy
    // left by a run that was killed before it could restore is the user's settings, so
    // it is kept (and restored at the end of this run) instead of being overwritten.
    backupSettings()
    {
        const files = this.adb.run(['shell', 'run-as', this.options.packageName, 'ls', 'files']);
        if (files.split(/\s+/).includes(SETTINGS_BACKUP.replace(/^files\//, '')))
        {
            console.log('settings backup of an interrupted run found: it is restored at the end');
        }
        else
        {
            this.adb.run(['shell', 'run-as', this.options.packageName, 'cp', 'files/gs.ini', SETTINGS_BACKUP]);
        }
        const copy = this.adb.run(['shell', 'run-as', this.options.packageName, 'cat', SETTINGS_BACKUP]);
        assert(copy.includes('[gs]'), `settings backup failed: ${copy.slice(0, 200)}`);
    }

    // Restores the settings file saved by backupSettings() with the app stopped (it
    // saves settings while running) and starts the app again.
    async restoreSettings()
    {
        this.adb.run(['shell', 'am', 'force-stop', this.options.packageName]);
        this.adb.run(['shell', 'run-as', this.options.packageName, 'cp', SETTINGS_BACKUP, 'files/gs.ini']);
        this.adb.run(['shell', 'run-as', this.options.packageName, 'rm', SETTINGS_BACKUP]);
        await this.startApp();
    }

    // Reads a [section] key=value entry of the app's settings file (gs.ini, debuggable
    // build: run-as); '' when it is missing.
    settingsValue(section, key)
    {
        const text = this.adb.run(['shell', 'run-as', this.options.packageName, 'cat', 'files/gs.ini']);
        let current = '';
        for (const raw of text.split(/\r?\n/))
        {
            const line = raw.trim();
            const header = /^\[(.+)\]$/.exec(line);
            if (header)
            {
                current = header[1];
            }
            else if (current === section && line.startsWith(`${key}=`))
            {
                return line.slice(key.length + 1);
            }
        }
        return '';
    }

    async restartApp()
    {
        this.adb.run(['shell', 'am', 'force-stop', this.options.packageName]);
        await this.gs.waitFor('app stopped', async () => this.adb.pidOf(this.options.packageName) === '', 10000, 250);
        await this.startApp();
    }

    // Starts the app and waits until its MCP server accepts input.
    async startApp()
    {
        this.adb.run(['shell', 'am', 'start', '-n', `${this.options.packageName}/${this.options.activity}`]);
        await this.gs.waitFor('app process', async () => this.adb.pidOf(this.options.packageName) !== '', 20000);
        this.adb.forwardMcp();
        await this.gs.waitFor('MCP server', async () =>
        {
            try
            {
                return (await this.gs.snapshot()).synthetic_input_enabled === true;
            }
            catch (e)
            {
                return false;
            }
        }, 30000, 1000);
    }
}

// Copy of gs.ini in the app's private directory for the duration of a run.
const SETTINGS_BACKUP = 'files/gs.ini.device-test-backup';
// Mode labels of the OpenIPC transports by camera firmware (--firmware).
const OPENIPC_MODES = { wfb: 'OpenIPC WFB-ng', apfpv: 'OpenIPC APFPV' };
// Mode of the camera under test; set from --firmware before the tests run.
let OPENIPC = OPENIPC_MODES.wfb;
const RAW = 'ESP32 RAW Broadcast';
// Menu paths of the OpenIPC camera pages (from the OpenIPC main menu).
const OSD_PAGE = ['Camera Settings', 'OSD'];
const ELEMENTS_PAGE = [...OSD_PAGE, 'Mavlink Elements'];
const PICTURE_PAGE = ['Camera Settings', 'Picture'];
const CAMERA_LINK_PAGE = ['Camera Settings', 'Link'];
const LENS_PAGE = [...PICTURE_PAGE, 'Lens Correction'];
const LINK_PAGE = ['Ground Station Settings', 'Link and Wifi Settings'];

// What the MAVLink OSD shows for TelemetryInjector.mavlinkBurst(), drawn with INAV's
// symbol glyphs. The snapshot shows a glyph code as its ASCII character, "?" outside
// 0x20-0x7e: battery icon 0x64 "d", volt 0x1F "?", satellites 0x08 0x09 "??", altitude
// m 0x76 "v", km/h 0x90 "?", throttle 0x95 "?".
const MAVLINK_OSD_VOLTAGE = 'd16.4?';
const MAVLINK_OSD_TEXTS = ['??14', '123v', '56?', '?42', '77%'];

//===================================================================================
//===================================================================================
// Test cases in run order. Each gets (steps, injector) and throws on failure. cameras
// lists the cameras a test needs (default: the OpenIPC camera only).
const TESTS = [
    {
        name: 'openipc-debug-menu',
        description: 'Debugging menu in OpenIPC mode: only Toggle Statistics; the Statistics rows are filled',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            await s.waitOpenIpcVideo();
            const menu = await s.gs.goto('Ground Station Settings', 'Debuging');
            const items = menu.lines.filter((l) => /^\[[ *]\]/.test(l)).map((l) => l.slice(4));
            assert(items.length === 1 && items[0] === 'Toggle Statistics', `items: ${items.join(', ')}`);
            await s.gs.closeMenu();
            const stats = await s.openIpcStats();
            for (const name of ['Channel', 'Adapters', 'RSSI', 'Video', 'FPS', 'Bitrate', 'Packets', 'Lost', 'Telemetry'])
            {
                assert(stats[name] !== undefined && stats[name] !== '', `no ${name} row`);
            }
            return `${Object.keys(stats).length} rows, ${stats.Video} ${stats.Bitrate}`;
        },
    },
    {
        name: 'openipc-live-video',
        description: 'OpenIPC mode receives and decodes the camera stream',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            const video = await s.waitOpenIpcVideo();
            assert(video.width >= 640 && video.height >= 360, `unexpected resolution ${video.width}x${video.height}`);
            const menu = await s.gs.openMainMenu();
            assert(menu.lines.some((l) => /Adapters:\s+[1-9].*RSSI:\s+-\d+ dBm/.test(l)), 'no adapter/RSSI line on the main menu');
            await s.gs.closeMenu();
            const stats = await s.openIpcStats();
            assert(Steps.statsCount(stats, 'Adapters') >= 1 && /^-\d+ dBm$/.test(stats.RSSI || ''), `Statistics: adapters ${stats.Adapters}, RSSI ${stats.RSSI}`);
            return `${video.codec} ${video.width}x${video.height} ${video.fps} fps ${video.mbit} Mbit/s`;
        },
    },
    {
        name: 'openipc-link-status',
        description: 'Link page: RAW TX Interface first, link id, no counter lines; Statistics: key loaded (no decrypt flood), adaptive-link uplink sending',
        firmware: 'wfb',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            const menu = await s.gs.goto(...LINK_PAGE);
            assert(/RAW TX Interface: \S/.test(menu.lines[0]), `first row "${menu.lines[0]}"`);
            assert(Gs.value(menu, 'Link ID') === '7669206', `Link ID ${Gs.value(menu, 'Link ID')}`);
            // The menu keeps short lines; the counters are on the Statistics overlay.
            assert(/^(20|40) MHz$/.test(Gs.value(menu, 'GS Bandwidth') || ''), `GS Bandwidth "${Gs.value(menu, 'GS Bandwidth')}"`);
            assert(Gs.findLine(menu, 'Adaptive Link') < 0, 'the Adaptive Link switch is still on the Link page');
            assert(menu.lines.every((l) => !/Uplink:|Packets:|Decrypt errors:|Video:/.test(l)), 'counter lines are still on the Link page');
            const before = await s.openIpcStats();
            assert(before.Key === 'loaded', `Key ${before.Key}`);
            assert(Number.isFinite(Steps.statsCount(before, 'Uplink sent')), 'no Uplink sent row');
            // "10/15, 3 fixed" once the camera's session key arrived, "-, 0 fixed" without a camera.
            assert(/^(\d+\/\d+|-), \d+ fixed$/.test(before.FEC || ''), `FEC row "${before.FEC}"`);
            await sleep(3000);
            const after = await s.openIpcStats();
            const sent = Steps.statsCount(after, 'Uplink sent') - Steps.statsCount(before, 'Uplink sent');
            assert(sent >= 10, `adaptive link sent only ${sent} messages in 3 s`);
            assert(Steps.statsCount(after, 'Uplink failed') === Steps.statsCount(before, 'Uplink failed'), 'uplink sends failed');
            const decrypt = Steps.statsCount(after, 'Decrypt errors');
            const packets = Steps.statsCount(after, 'Packets');
            assert(decrypt < packets / 100, `decrypt errors ${decrypt} of ${packets} packets: wrong gs.key?`);
            await s.gs.closeMenu();
            return `uplink ${sent} messages / 3 s`;
        },
    },
    {
        name: 'openipc-telemetry-forwarding',
        description: 'Telemetry page; camera telemetry is forwarded to the GS UART / BLE share, GS telemetry goes to the camera (radio port 0x90)',
        firmware: 'wfb',
        needsCamera: true,
        run: async (s, injector) =>
        {
            await s.setMode(OPENIPC);
            await s.waitOpenIpcVideo();
            const menu = await s.gs.goto('Ground Station Settings', 'Telemetry');
            assert(menu.title === 'GS Settings -> Telemetry', `title "${menu.title}"`);
            const text = menu.lines.join('\n');
            assert(/Telemetry UART: /.test(text), 'no Telemetry UART row');
            assert(/Camera -> GS: /.test(text) && /GS -> Camera: /.test(text), 'no telemetry counter lines');
            const counters = async () => (await s.gs.snapshot()).openipc_telemetry;
            assert((await counters()).uplink_supported, 'WFB-ng mode reports no uplink');

            // Downlink: datagrams sent to the camera's wfb_tx come out of the session.
            const down_before = (await counters()).down_bytes;
            injector.start(() => injector.mavlinkBurst());
            try
            {
                await s.gs.waitFor('camera telemetry forwarded', async () => (await counters()).down_bytes > down_before, 10000, 250);
            }
            finally
            {
                injector.stop();
            }
            const down = (await counters()).down_bytes - down_before;

            // Uplink: bytes queued as GS UART input go out on the telemetry transmitter.
            const up_before = await counters();
            const packet = injector.mavlinkBurst().subarray(0, 17);
            for (let i = 0; i < 10; i++)
            {
                await s.gs.injectTelemetry(packet);
                await sleep(100);
            }
            const expected = up_before.up_bytes + 10 * packet.length;
            // The session status refreshes once per second.
            await s.gs.waitFor('uplink sent', async () => (await counters()).up_bytes >= expected, 5000, 250);
            const up_after = await counters();
            assert(up_after.up_dropped_bytes === up_before.up_dropped_bytes, 'uplink bytes dropped');
            await s.gs.closeMenu();
            return `down ${down} B, up ${up_after.up_bytes - up_before.up_bytes} B`;
        },
    },
    {
        name: 'apfpv-telemetry-page',
        description: 'Telemetry page in OpenIPC APFPV mode: uplink reported unsupported, GS bytes counted as not sent',
        firmware: 'apfpv',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            await s.waitOpenIpcVideo();
            const menu = await s.gs.goto('Ground Station Settings', 'Telemetry');
            assert(/GS -> Camera: not supported/.test(menu.lines.join('\n')), 'uplink not reported unsupported');
            const before = (await s.gs.snapshot()).openipc_telemetry;
            assert(!before.uplink_supported, 'APFPV mode reports an uplink');
            await s.gs.injectTelemetry(Buffer.from('0123456789', 'hex'));
            await s.gs.waitFor('uplink counted as dropped',
                async () => (await s.gs.snapshot()).openipc_telemetry.up_dropped_bytes >= before.up_dropped_bytes + 5, 5000, 250);
            await s.gs.closeMenu();
        },
    },
    {
        name: 'openipc-msp-osd',
        description: 'MSP DisplayPort telemetry is drawn into the OSD grid as the FC laid it out',
        // APFPV cameras draw their OSD into the video (msposd -z): no telemetry stream.
        firmware: 'wfb',
        needsCamera: true,
        run: async (s, injector) =>
        {
            await s.reselectMode(OPENIPC, RAW);
            await s.waitOpenIpcVideo();
            let tick = 0;
            injector.start(() => TelemetryInjector.mspScreen([[2, 10, 'MSP OSD TEST'], [15, 1, `T ${String(++tick).padStart(5, '0')}`]]));
            try
            {
                await s.gs.waitFor('MSP OSD text', async () => Steps.osdText(await s.osdRows(), 2, 10, 12) === 'MSP OSD TEST', 10000);
                // The camera link loses telemetry in bursts of up to ~1.5 s at its top
                // adaptive-link profile, so the counter gets a few seconds to move.
                const tickOf = async () =>
                {
                    const match = /^T (\d{5})$/.exec(Steps.osdText(await s.osdRows(), 15, 1, 7));
                    return match ? Number(match[1]) : -1;
                };
                const first = await tickOf();
                assert(first >= 0, 'no MSP tick on the OSD');
                await s.gs.waitFor('MSP OSD update', async () => (await tickOf()) > first, 5000, 250)
                    .catch(() => { throw new Error('MSP OSD does not update'); });
                const menu = await s.gs.goto(...OSD_PAGE);
                assert(Gs.value(menu, 'Telemetry') === 'MSP', `telemetry protocol ${Gs.value(menu, 'Telemetry')}`);
                await s.gs.closeMenu();
            }
            finally
            {
                injector.stop();
            }
        },
    },
    {
        name: 'openipc-mavlink-osd',
        description: 'MAVLink telemetry is drawn as a virtual OSD at the configured element positions',
        firmware: 'wfb',
        needsCamera: true,
        run: async (s, injector) =>
        {
            await s.reselectMode(OPENIPC, RAW);
            await s.waitOpenIpcVideo();
            injector.start(() => injector.mavlinkBurst());
            try
            {
                await s.gs.goto(...OSD_PAGE);
                await s.waitTelemetryProtocol('MAVLink');
                await s.gs.enter('Mavlink Elements');
                const mode = await s.elementPosition('Flight Mode');
                const armed = await s.elementPosition('Armed');
                const voltage = await s.elementPosition('Voltage');
                await s.gs.closeMenu();
                const rows = await s.osdRows();
                const expect = (pos, text) =>
                {
                    const found = Steps.osdText(rows, pos.y, pos.x, text.length);
                    assert(found === text, `expected "${text}" at ${pos.x},${pos.y}, found "${found}"`);
                };
                expect(mode, 'STAB');
                expect(armed, 'ARMED');
                expect(voltage, MAVLINK_OSD_VOLTAGE);
                const all = rows.join('\n');
                for (const text of MAVLINK_OSD_TEXTS)
                {
                    assert(all.includes(text), `"${text}" missing from the OSD`);
                }
            }
            finally
            {
                injector.stop();
            }
        },
    },
    {
        name: 'openipc-osd-layout',
        description: 'OSD menu moves and hides MAVLink elements; the layout persists across restart; Reset Layout',
        firmware: 'wfb',
        needsCamera: true,
        run: async (s, injector) =>
        {
            await s.reselectMode(OPENIPC, RAW);
            await s.waitOpenIpcVideo();
            injector.start(() => injector.mavlinkBurst());
            let moved = false;
            let hidden = false;
            try
            {
                let menu = await s.gs.goto(...OSD_PAGE);
                await s.waitTelemetryProtocol('MAVLink');
                // From the default layout, so the reset at the end can be checked against
                // the starting position (the user's own layout comes back with gs.ini).
                moved = true;
                await s.gs.enter('Mavlink Elements');
                await s.gs.enter('Reset Layout');
                const original = await s.elementPosition('Voltage');
                await s.gs.enter('Voltage');
                await s.gs.select('X');
                await s.gs.keys('RIGHT', 'RIGHT', 'RIGHT');
                await s.gs.select('Y');
                await s.gs.keys('LEFT');
                menu = await s.gs.menu();
                assert(Number(Gs.value(menu, 'X')) === original.x + 3, `X ${Gs.value(menu, 'X')}`);
                assert(Number(Gs.value(menu, 'Y')) === original.y - 1, `Y ${Gs.value(menu, 'Y')}`);
                await s.gs.closeMenu();
                await s.gs.waitFor('moved voltage', async () => Steps.osdText(await s.osdRows(), original.y - 1, original.x + 3, MAVLINK_OSD_VOLTAGE.length) === MAVLINK_OSD_VOLTAGE, 5000);

                // Hide, check, show again. The moved voltage must stay drawn while Armed is
                // hidden: a blank OSD would hide ARMED too.
                await s.gs.goto(...ELEMENTS_PAGE, 'Armed');
                await s.gs.enter('Show');
                hidden = true;
                assert(Gs.value(await s.gs.menu(), 'Show') === 'Off', 'Show did not toggle');
                await s.gs.closeMenu();
                await s.gs.waitFor('hidden Armed', async () =>
                {
                    const rows = await s.osdRows();
                    return !rows.join('\n').includes('ARMED') &&
                           Steps.osdText(rows, original.y - 1, original.x + 3, MAVLINK_OSD_VOLTAGE.length) === MAVLINK_OSD_VOLTAGE;
                }, 5000);
                await s.gs.goto(...ELEMENTS_PAGE, 'Armed');
                await s.gs.enter('Show');
                assert(Gs.value(await s.gs.menu(), 'Show') === 'On', 'Show did not toggle back');
                hidden = false;
                await s.gs.closeMenu();
                await s.gs.waitFor('Armed shown again', async () => (await s.osdRows()).join('\n').includes('ARMED'), 5000);

                // The moved position survives an app restart (settings file).
                injector.stop();
                await s.restartApp();
                await s.waitOpenIpcVideo();
                menu = await s.gs.goto(...ELEMENTS_PAGE);
                const persisted = await s.elementPosition('Voltage');
                assert(persisted.x === original.x + 3 && persisted.y === original.y - 1, `after restart Voltage at ${JSON.stringify(persisted)}`);

                menu = await s.gs.enter('Reset Layout');
                moved = false;
                const reset = await s.elementPosition('Voltage');
                assert(reset.x === original.x && reset.y === original.y, `after reset Voltage at ${JSON.stringify(reset)}`);
                await s.gs.closeMenu();
            }
            finally
            {
                injector.stop();
                // A failure part way leaves the default layout (Reset Layout restores each
                // element's default position and Show), not a moved voltage or a hidden
                // Armed. The suite restores the user's own layout with gs.ini at the end.
                if (moved || hidden)
                {
                    await s.gs.goto(...ELEMENTS_PAGE);
                    await s.gs.enter('Reset Layout');
                    await s.gs.closeMenu();
                }
            }
        },
    },
    {
        name: 'openipc-osd-font',
        description: 'The OSD font chosen on the OSD page belongs to the camera (link id / AP BSSID) and survives a restart',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            // The OSD page shortens names over 24 characters to 21 + "...", the font list
            // those over 30 to 28 + "...": compare the first 21 characters.
            const same = (a, b) => a.slice(0, 21) === b.slice(0, 21);
            const original = Gs.value(await s.gs.goto(...OSD_PAGE), 'OSD Font');
            assert(original, 'no OSD Font row on the OpenIPC OSD page');
            // The camera key as the Link page shows it: "link_<id>" for wfb-ng (gs.ini
            // has no link id entry while it is the default), "ap_<bssid>" for APFPV.
            const linkMenu = await s.gs.goto(...LINK_PAGE);
            let cameraKey = '';
            if (s.options.firmware === 'apfpv')
            {
                const joined = Steps.apfpvJoined(await s.openIpcStats());
                assert(joined, 'not joined to an ap_... camera (Statistics rows)');
                cameraKey = joined.key;
            }
            else
            {
                const linkMatch = /Link ID:\s*(\d+)/.exec(linkMenu.lines.join('\n'));
                assert(linkMatch, 'no Link ID on the Link page');
                cameraKey = `link_${linkMatch[1]}`;
            }
            await s.gs.goto(...OSD_PAGE);
            const gsFont = s.settingsValue('gs', 'osd_font');
            let changed = false;
            let other = '';
            try
            {
                let menu = await s.gs.enter('OSD Font');
                const fonts = menu.lines.map((l) => l.replace(/^\[[ *]\]\s*/, '').trim()).filter((l) => l !== '');
                other = fonts.find((f) => !same(f, original));
                assert(other, `only one OSD font installed: ${JSON.stringify(fonts)}`);
                // Set before the key: if reading the menu back fails, the font may already
                // have changed.
                changed = true;
                menu = await s.gs.enter(other);
                assert(same(Gs.value(menu, 'OSD Font') || '', other), `OSD page shows ${Gs.value(menu, 'OSD Font')} after choosing ${other}`);
                // Stored for this camera, not as the GS font that RAW mode and cameras
                // without their own choice use.
                const stored = s.settingsValue(`openipc_camera_${cameraKey}`, 'osd_font');
                assert(same(stored, other), `[openipc_camera_${cameraKey}] osd_font is "${stored}", expected ${other}`);
                assert(s.settingsValue('gs', 'osd_font') === gsFont, `the GS font changed to "${s.settingsValue('gs', 'osd_font')}"`);
                await s.restartApp();
                const after = Gs.value(await s.gs.goto(...OSD_PAGE), 'OSD Font');
                assert(same(after || '', other), `after a restart the OSD font is ${after}, expected ${other}`);
            }
            finally
            {
                if (changed)
                {
                    await s.gs.goto(...OSD_PAGE);
                    await s.gs.enter('OSD Font');
                    await s.gs.enter(original.replace(/\.{3}$/, ''));
                    await s.gs.closeMenu();
                }
            }
            return `${original} -> ${other} (${cameraKey}, kept over a restart)`;
        },
    },
    {
        name: 'openipc-osd-per-camera',
        description: 'OSD on/off and element positions are stored for the camera (link id / AP BSSID), not as the default layout, and survive a restart',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            // The camera key as Camera Settings shows it (an APFPV camera once joined).
            const cameraKey = await s.gs.waitFor('camera key', async () =>
            {
                const match = /Camera:\s+(link_\d+|ap_[0-9a-f]{12})\b/.exec((await s.gs.goto('Camera Settings')).lines.join('\n'));
                return match ? match[1] : null;
            }, 45000, 2000);
            const section = `openipc_camera_${cameraKey}`;
            // Voltage is element 2 (OpenIpcOsdElement::Voltage): keys osd_2_x / osd_2_y.
            await s.gs.goto(...ELEMENTS_PAGE);
            const original = await s.elementPosition('Voltage');
            const defaultX = s.settingsValue('openipc', 'osd_2_x');
            const enabled = Gs.value(await s.gs.goto(...OSD_PAGE), 'Mavlink OSD');
            let moved = false;
            let toggled = false;
            try
            {
                await s.gs.goto(...ELEMENTS_PAGE, 'Voltage');
                await s.gs.select('X');
                moved = true;
                await s.gs.keys('RIGHT', 'RIGHT');
                await s.gs.closeMenu();
                assert(s.settingsValue(section, 'osd_2_x') === String(original.x + 2),
                       `[${section}] osd_2_x is "${s.settingsValue(section, 'osd_2_x')}", expected ${original.x + 2}`);
                assert(s.settingsValue('openipc', 'osd_2_x') === defaultX, 'the default layout changed with the camera\'s');

                await s.gs.goto(...OSD_PAGE);
                toggled = true;
                const flipped = Gs.value(await s.gs.enter('Mavlink OSD'), 'Mavlink OSD');
                assert(flipped !== enabled, `OSD did not toggle (${enabled})`);
                assert(s.settingsValue(section, 'osd_enabled') === (flipped === 'On' ? '1' : '0'),
                       `[${section}] osd_enabled is "${s.settingsValue(section, 'osd_enabled')}" with OSD ${flipped}`);
                await s.gs.enter('Mavlink OSD');
                toggled = false;
                await s.gs.closeMenu();

                await s.restartApp();
                // Loaded when the camera is known again (an APFPV camera after joining).
                await s.gs.waitFor('camera layout after restart', async () =>
                {
                    await s.gs.goto(...ELEMENTS_PAGE);
                    return (await s.elementPosition('Voltage')).x === original.x + 2;
                }, 45000, 2000);
                await s.gs.closeMenu();
            }
            finally
            {
                // The suite restores gs.ini at its end; this keeps the following tests on
                // the camera's layout as it was.
                if (toggled)
                {
                    await s.gs.goto(...OSD_PAGE);
                    await s.gs.enter('Mavlink OSD');
                }
                if (moved)
                {
                    await s.gs.goto(...ELEMENTS_PAGE, 'Voltage');
                    await s.gs.select('X');
                    await s.gs.keys('LEFT', 'LEFT');
                }
                await s.gs.closeMenu();
            }
            return `${cameraKey}: Voltage x ${original.x} -> ${original.x + 2} kept over a restart, default layout unchanged`;
        },
    },
    {
        name: 'openipc-lens-correction',
        description: 'OpenIPC keeps a lens profile per camera (persists across restart); Calibrate captures 10 video frames',
        run: async (s) =>
        {
            await s.reselectMode(OPENIPC, RAW);
            await s.waitOpenIpcVideo();
            const keyMatch = /Camera:\s*((?:link|ap)_\S+)/.exec((await s.gs.goto('Camera Settings')).lines.join('\n'));
            assert(keyMatch, 'Camera Settings shows no camera key');
            const cameraKey = keyMatch[1];
            const sharedEnabled = s.settingsValue('openipc', 'lens_enabled');
            let menu = await s.gs.goto(...LENS_PAGE);
            assert(menu.title === 'Camera Settings -> Lens Correction', `title ${menu.title}`);
            const original = Gs.value(menu, 'Enabled');
            assert(original === 'On' || original === 'Off', `Enabled ${original}`);
            const toggled = original === 'On' ? 'Off' : 'On';
            try
            {
                menu = await s.gs.enter('Enabled');
                assert(Gs.value(menu, 'Enabled') === toggled, `Enabled ${Gs.value(menu, 'Enabled')}`);
                // Stored for this camera, not as the profile of cameras without their own.
                const stored = s.settingsValue(`openipc_camera_${cameraKey}`, 'lens_enabled');
                assert(stored === (toggled === 'On' ? '1' : '0'), `[openipc_camera_${cameraKey}] lens_enabled is "${stored}"`);
                assert(s.settingsValue('openipc', 'lens_enabled') === sharedEnabled, 'the shared lens profile changed');

                // Stored in the GS settings, not in an air config: survives a restart.
                await s.restartApp();
                await s.waitOpenIpcVideo();
                menu = await s.gs.goto(...LENS_PAGE);
                assert(Gs.value(menu, 'Enabled') === toggled, `after restart Enabled ${Gs.value(menu, 'Enabled')}`);
            }
            finally
            {
                // Back to the user's setting also when a step above failed.
                menu = await s.gs.goto(...LENS_PAGE);
                if (Gs.value(menu, 'Enabled') !== original)
                {
                    menu = await s.gs.enter('Enabled');
                }
            }
            assert(Gs.value(menu, 'Enabled') === original, 'Enabled did not toggle back');

            // Calibrate reads back 10 frames of the OpenIPC video; without a chessboard in
            // view the solve fails and the profile stays as it was.
            s.adb.run(['logcat', '-c']);
            menu = await s.gs.enter('Calibrate...');
            assert(!menu.visible, 'calibration did not hide the menu');
            assert((await s.gs.snapshot()).calibration.active, 'calibration is not active');
            for (let i = 1; i <= 10; i++)
            {
                await s.gs.key('ENTER');
                // Each capture key takes the next latched video frame.
                await s.gs.waitFor(`calibration frame ${i}`, async () =>
                {
                    const calibration = (await s.gs.snapshot()).calibration;
                    return calibration.captured_frames >= i || !calibration.active;
                }, 5000, 200);
            }
            // The menu returns by itself once the solve has run, without another key.
            menu = await s.gs.waitFor('calibration result', async () =>
            {
                const current = await s.gs.menu();
                return current.visible && current.title === 'Camera Settings -> Lens Correction' ? current : null;
            }, 60000, 1000);
            const log = s.adb.run(['logcat', '-d', '-s', 'esp32-cam-fpv']);
            assert(/Camera calibration (applied|failed)/.test(log), 'no calibration result in the log');
            if (/Camera calibration failed/.test(log))
            {
                assert(Gs.value(menu, 'Enabled') === original, 'failed calibration changed the profile');
            }
            await s.gs.closeMenu();
        },
    },
    {
        name: 'openipc-camera-settings',
        description: 'Camera Settings -> Picture reads the camera\'s video settings (wfb-ng tunnel / APFPV station, known passwords) and changes Mirror (APFPV firmware: Flip Image, video modes listed) on the camera',
        run: async (s) =>
        {
            const apfpv = OPENIPC === OPENIPC_MODES.apfpv;
            await s.setMode(OPENIPC);
            if (apfpv)
            {
                await s.waitApfpvJoined();
            }
            const video = await s.waitOpenIpcVideo();
            await s.gs.goto(...PICTURE_PAGE);
            const settings = await s.waitCameraSettled();
            assert(settings.state === 'ready', `state ${settings.state}: ${settings.message}`);
            assert(settings.api === (apfpv ? 'apfpv' : 'majestic'), `camera API ${settings.api}`);
            assert(settings.size === `${video.width}x${video.height}`, `camera size ${settings.size}, video ${video.width}x${video.height}`);
            assert(settings.codec.toUpperCase() === video.codec, `camera codec ${settings.codec}, video ${video.codec}`);
            const menu = await s.gs.menu();
            // The camera's adaptive link sets the bitrate.
            assert(Gs.findLine(menu, 'Bitrate') < 0, 'a Bitrate row is shown');
            assert(Gs.findLine(menu, 'Lens Correction') >= 0, 'no Lens Correction row');
            // The APFPV firmware changes size and fps together as a video mode, and turns
            // the picture (flip and mirror together).
            const setting = apfpv ? 'Flip Image' : 'Mirror';
            const valueOf = (camera) => (apfpv ? camera.flip && camera.mirror : camera.mirror);
            if (apfpv)
            {
                assert(settings.video_modes > 0, 'the camera listed no video modes');
                const mode = settings.video_mode || `${settings.size} ${settings.fps} fps`;
                assert(Gs.value(menu, 'Video Mode') === mode, `Video Mode row "${Gs.value(menu, 'Video Mode')}", expected "${mode}"`);
                assert(Gs.findLine(menu, 'Resolution') < 0 && Gs.findLine(menu, 'Mirror') < 0, 'majestic rows shown for an APFPV camera');
            }
            else
            {
                assert(Gs.value(menu, 'Resolution') === settings.size, `Resolution row "${Gs.value(menu, 'Resolution')}"`);
                assert(Gs.value(menu, 'FPS') === String(settings.fps), `FPS row "${Gs.value(menu, 'FPS')}"`);
                assert(Gs.value(menu, 'Codec') === settings.codec.toUpperCase(), `Codec row "${Gs.value(menu, 'Codec')}"`);
            }
            const before = valueOf(settings);
            let changed = false;
            try
            {
                await s.gs.enter(setting);
                changed = true;
                const saved = await s.waitCameraSettled();
                assert(saved.state === 'ready' && saved.message === 'Saved' && valueOf(saved) === !before,
                       `after the change: ${saved.state} "${saved.message}" ${setting} ${valueOf(saved)}`);
                // Read again from the camera.
                await s.gs.goto(...PICTURE_PAGE);
                const reread = await s.waitCameraSettled();
                assert(reread.state === 'ready' && valueOf(reread) === !before, `read back: ${reread.state} ${setting} ${valueOf(reread)}`);
                assert(Gs.value(await s.gs.menu(), setting) === (!before ? 'On' : 'Off'), `${setting} row does not show the change`);
                await s.gs.enter(setting);
                changed = false;
                const restored = await s.waitCameraSettled();
                assert(restored.state === 'ready' && valueOf(restored) === before, `restore: ${restored.state} ${setting} ${valueOf(restored)}`);
            }
            finally
            {
                if (changed)
                {
                    await s.gs.goto(...PICTURE_PAGE);
                    await s.waitCameraSettled();
                    await s.gs.enter(setting);
                    await s.waitCameraSettled();
                }
                await s.gs.closeMenu();
            }
            const modes = apfpv ? `, ${settings.video_modes} video modes (${settings.video_mode || 'none set'})` : '';
            return `${settings.size} ${settings.fps} fps ${settings.bitrate_kbps} kbit/s ${settings.codec}${modes}; ${setting} ${before} -> ${!before} -> ${before}`;
        },
    },
    {
        name: 'openipc-camera-link',
        description: 'Camera Settings -> Link reads the camera\'s STBC and LDPC; a changed LDPC is saved and offers a restart, changed back it does not (the camera is not restarted)',
        firmware: 'wfb',
        needsCamera: true,
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            await s.waitOpenIpcVideo();
            const restartRow = async () => Gs.findLine(await s.gs.menu(), 'Restart Camera to Apply') >= 0;
            // The page reads the radio settings by itself after the video settings.
            const open = async () =>
            {
                await s.gs.goto(...CAMERA_LINK_PAGE);
                return await s.gs.waitFor('radio settings', async () =>
                {
                    const settings = await s.cameraSettings();
                    return settings.state === 'ready' && settings.radio_available ? settings : null;
                }, 30000, 500);
            };
            const settings = await open();
            const menu = await s.gs.menu();
            assert(Gs.value(menu, 'STBC') === (settings.stbc ? 'On' : 'Off'), `STBC row "${Gs.value(menu, 'STBC')}"`);
            assert(Gs.value(menu, 'LDPC') === (settings.ldpc ? 'On' : 'Off'), `LDPC row "${Gs.value(menu, 'LDPC')}"`);
            assert(!settings.restart_needed && !(await restartRow()), 'a restart is offered without a change');
            let changed = false;
            try
            {
                await s.gs.enter('LDPC');
                changed = true;
                const saved = await s.waitCameraSettled();
                assert(saved.message === 'Saved' && saved.ldpc === !settings.ldpc, `after the change: "${saved.message}" LDPC ${saved.ldpc}`);
                assert(saved.restart_needed && await restartRow(), 'no restart offered after the change');
                await s.gs.enter('LDPC');
                const restored = await s.waitCameraSettled();
                changed = restored.ldpc !== settings.ldpc;
                assert(!changed, `restore: "${restored.message}" LDPC ${restored.ldpc}`);
                assert(!restored.restart_needed && !(await restartRow()), 'a restart is offered for the values in use');
            }
            finally
            {
                if (changed)
                {
                    await open();
                    await s.gs.enter('LDPC');
                    await s.waitCameraSettled();
                }
                await s.gs.closeMenu();
            }
            return `STBC ${settings.stbc}, LDPC ${settings.ldpc} -> ${!settings.ldpc} -> ${settings.ldpc}`;
        },
    },
    {
        name: 'openipc-camera-record',
        description: 'Record on Camera switches majestic\'s recording to the camera\'s SD card (records.enabled) on, reads it back, and off again',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            if (OPENIPC === OPENIPC_MODES.apfpv)
            {
                await s.waitApfpvJoined();
            }
            await s.gs.goto('Camera Settings');
            const settings = await s.waitCameraSettled();
            assert(settings.state === 'ready', `state ${settings.state}: ${settings.message}`);
            const before = settings.records;
            assert(Gs.value(await s.gs.menu(), 'Record on Camera') === (before ? 'On' : 'Off'), 'Record on Camera row');
            let changed = false;
            try
            {
                await s.gs.enter('Record on Camera');
                changed = true;
                const saved = await s.waitCameraSettled();
                assert(saved.state === 'ready' && saved.message === 'Saved' && saved.records === !before,
                       `after the change: ${saved.state} "${saved.message}" records ${saved.records}`);
                await s.gs.goto('Camera Settings');
                const reread = await s.waitCameraSettled();
                assert(reread.records === !before, `read back: records ${reread.records}`);
                await s.gs.enter('Record on Camera');
                changed = false;
                const restored = await s.waitCameraSettled();
                assert(restored.state === 'ready' && restored.records === before, `restore: ${restored.state} records ${restored.records}`);
            }
            finally
            {
                if (changed)
                {
                    await s.gs.goto('Camera Settings');
                    await s.waitCameraSettled();
                    await s.gs.enter('Record on Camera');
                    await s.waitCameraSettled();
                }
                await s.gs.closeMenu();
            }
            return `Record on Camera ${before} -> ${!before} -> ${before}`;
        },
    },
    {
        name: 'openipc-camera-password',
        description: 'No known camera password: Yes/No prompt, then the on-screen keyboard (Go) types it with the menu keys; the password is kept for the camera',
        run: async (s) =>
        {
            if (s.options.packageName !== 'com.esp32camfpv.gogs')
            {
                return 'skipped: the on-screen keyboard is built for the Oculus Go only';
            }
            const apfpv = OPENIPC === OPENIPC_MODES.apfpv;
            await s.setMode(OPENIPC);
            // The camera key as Camera Settings shows it (an APFPV camera once joined).
            const cameraKey = await s.gs.waitFor('camera key', async () =>
            {
                const match = /Camera:\s+(link_\d+|ap_[0-9a-f]{12})\b/.exec((await s.gs.goto('Camera Settings')).lines.join('\n'));
                return match ? match[1] : null;
            }, 45000, 2000);
            const ready = await s.waitCameraSettled();
            assert(ready.state === 'ready', `camera settings ${ready.state}: ${ready.message}`);
            await s.gs.closeMenu();
            const section = `openipc_camera_${cameraKey}`;
            // The password that works (never printed: it is the camera's).
            const password = s.settingsValue(section, 'camera_password');
            assert(password !== '', 'the working password was not stored for the camera');
            const list = s.settingsValue('openipc', 'camera_passwords');
            try
            {
                await s.setSettingsValueStopped('openipc', 'camera_passwords', 'device-test-1,device-test-2', true);
                await s.setSettingsValueStopped(section, 'camera_password', 'device-test-0', true);
                await s.startApp();
                if (apfpv)
                {
                    await s.waitApfpvJoined();
                }
                await s.waitOpenIpcVideo();
                await s.gs.goto('Camera Settings');
                await s.gs.waitFor('password prompt', async () => (await s.gs.menu()).title === 'Camera Settings -> Password', 30000, 500);
                // No: back to Camera Settings, which offers the keyboard and does not ask again.
                let menu = await s.gs.enter('No');
                assert(menu.title === 'OpenIPC -> Camera Settings', `after No: "${menu.title}"`);
                assert(Gs.findLine(menu, 'Camera password not known') >= 0, 'no "Camera password not known" line');
                await sleep(1000);
                assert((await s.gs.menu()).title === 'OpenIPC -> Camera Settings', 'the prompt came back');
                menu = await s.gs.enter('Enter Camera Password');
                assert(Gs.findLine(menu, 'Password: _') >= 0, `keyboard page: ${JSON.stringify(menu.lines.slice(0, 2))}`);
                // A wrong last character, deleted with G (Vol- held 3 s), then OK with R
                // (Vol+ held 3 s).
                await s.typeOnKeyboard(`${password}x`);
                assert(Gs.findLine(await s.gs.menu(), `Password: ${password}x_`) >= 0, 'the typed text is not shown');
                await s.gs.key('G');
                assert(Gs.findLine(await s.gs.menu(), `Password: ${password}_`) >= 0, 'G did not delete the last character');
                await s.gs.key('R');
                const settings = await s.waitCameraSettled();
                assert(settings.state === 'ready', `with the typed password: ${settings.state} "${settings.message}"`);
                assert((await s.gs.menu()).title === 'OpenIPC -> Camera Settings', 'OK did not return to Camera Settings');
                await s.gs.closeMenu();
                assert(s.settingsValue(section, 'camera_password') === password, 'the typed password was not stored for the camera');
            }
            finally
            {
                await s.setSettingsValueStopped('openipc', 'camera_passwords', list || '12345,12345678', true);
                if (s.settingsValue(section, 'camera_password') !== password)
                {
                    await s.setSettingsValueStopped(section, 'camera_password', password, true);
                }
                await s.startApp();
            }
            return `prompt, No, keyboard: ${password.length + 1} characters typed, one deleted, camera ready, password kept for ${cameraKey}`;
        },
    },
    {
        name: 'openipc-search',
        description: 'Search & Connect finds the camera after the GS was tuned to a wrong channel',
        firmware: 'wfb',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            const channel = Number.parseInt(Gs.value(await s.gs.openMainMenu(), 'Wifi Channel'), 10);
            assert(Number.isInteger(channel), 'no Wifi Channel value in the OpenIPC menu');
            // A wrong channel the search has to leave: 149, or 36 when the camera is on 149.
            const wrong = channel === 149 ? 36 : 149;
            await s.gs.enter('Wifi Channel');
            await s.gs.enter(new RegExp(`^${wrong}\\b`));
            await s.gs.closeMenu();
            assert(Number.parseInt(Gs.value(await s.gs.openMainMenu(), 'Wifi Channel'), 10) === wrong,
                   `GS not tuned to channel ${wrong}`);
            await s.gs.closeMenu();
            const started = Date.now();
            let menu = await s.gs.goto('Search & Connect');
            await s.gs.enter('Search');
            // Result texts of OpenIpcWfbTransport::advanceMenuSearchOrConnect().
            menu = await s.gs.waitFor('search result', async () =>
            {
                const m = await s.gs.menu();
                return m.lines.some((l) => /Found on channel|No OpenIPC camera found|Other wfb-ng link/.test(l)) ? m : null;
            }, 90000, 1000);
            const found = menu.lines.find((l) => /Found on channel/.test(l));
            const match = found ? /Found on channel (\d+)/.exec(found) : null;
            assert(match && Number(match[1]) === channel, `search result: ${menu.lines.join(' | ')} (camera on ${channel})`);
            const seconds = ((Date.now() - started) / 1000).toFixed(1);
            await s.waitOpenIpcVideo();
            return `${found.trim()} in ${seconds} s`;
        },
    },
    {
        name: 'apfpv-adapter',
        description: 'Select each available APFPV station adapter and Auto, verify live video and the independent RAW TX setting',
        firmware: 'apfpv',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            await s.waitApfpvJoined();
            const count = Steps.statsCount(await s.openIpcStats(), 'Adapters');
            const raw = s.settingsValue('gs', 'tx_interface');
            const slots = count >= 2 ? [1, 2, 0] : [1, 0];
            for (const slot of slots)
            {
                const page = await s.gs.goto(...LINK_PAGE);
                const previous = Gs.value(page, 'APFPV Adapter');
                const menu = await s.gs.enter('APFPV Adapter');
                assert(menu.visible && menu.title.includes('APFPV Adapter'), 'adapter menu did not open');
                assert(previous && Gs.selectedLine(menu) === Gs.findLine(menu, previous), 'wrong adapter highlighted');
                const label = slot ? 'RTL Adapter ' + slot : 'Auto';
                await s.gs.enter(label);
                await s.gs.waitFor('APFPV adapter setting', async () =>
                {
                    const link = await s.gs.menu();
                    return link.visible && Gs.value(link, 'APFPV Adapter') === label;
                }, 10000);
                assert(s.settingsValue('openipc', 'apfpv_adapter') === String(slot), 'slot was not persisted');
                assert(s.settingsValue('gs', 'tx_interface') === raw, 'RAW TX interface changed');
                await s.gs.closeMenu();
                await s.gs.waitFor('joined on ' + label, async () =>
                {
                    const stats = await s.openIpcStats();
                    return Steps.statsCount(stats, 'Station adapter') === (slot || 1) && Steps.apfpvJoined(stats);
                }, 45000);
                await s.waitOpenIpcVideo();
            }
            return 'video on ' + slots.map((slot) => slot || 'Auto').join(' -> ');
        },
    },
    {
        name: 'apfpv-link-status',
        description: 'Link page: SSID and join state; Statistics: GS/camera addresses, joined AP and channel, packets arrive without loss',
        firmware: 'apfpv',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            await s.waitOpenIpcVideo();
            const menu = await s.gs.goto(...LINK_PAGE);
            const text = menu.lines.join('\n');
            assert(/SSID:\s+\S/.test(text), 'no SSID line on the Link page');
            assert(/GS TX Power: \d+/.test(text) && /Full Scan on Loss: (On|Off)/.test(text), 'GS TX Power / Full Scan on Loss rows missing');
            assert(/Joined on channel \d+/.test(text), 'no "Joined on channel" line on the Link page');
            let stats = await s.openIpcStats();
            assert(stats['GS IP'] === '192.168.0.10' && stats['Camera IP'] === '192.168.0.1', `addresses ${stats['GS IP']} / ${stats['Camera IP']}`);
            const joined = Steps.apfpvJoined(stats);
            assert(joined, 'not joined to the camera');
            const counters = () =>
            {
                assert(Number.isFinite(Steps.statsCount(stats, 'Packets')) && Number.isFinite(Steps.statsCount(stats, 'Lost')), 'no Packets/Lost rows');
                return { packets: Steps.statsCount(stats, 'Packets'), lost: Steps.statsCount(stats, 'Lost') };
            };
            const before = counters();
            await sleep(3000);
            stats = await s.openIpcStats();
            const after = counters();
            const packets = after.packets - before.packets;
            const lost = after.lost - before.lost;
            assert(packets >= 60, `only ${packets} video packets in 3 s`);
            assert(lost <= packets / 100, `${lost} of ${packets} video packets lost in 3 s`);
            await s.gs.closeMenu();
            return `${joined.key} on channel ${joined.channel}: ${packets} packets / 3 s, ${lost} lost`;
        },
    },
    {
        name: 'apfpv-search',
        description: 'A wrong remembered channel is left for the camera\'s (and saved); Search & Connect reports the joined channel',
        firmware: 'apfpv',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            const joined = await s.waitApfpvJoined();
            const wrong = joined.channel === 149 ? 36 : 149;
            await s.setSettingsValueStopped('openipc', 'apfpv_channel', wrong);
            const started = Date.now();
            await s.startApp();
            await s.waitApfpvJoined(joined.channel);
            const seconds = ((Date.now() - started) / 1000).toFixed(1);
            await s.gs.waitFor('joined channel saved', async () =>
                s.settingsValue('openipc', 'apfpv_channel') === String(joined.channel), 10000, 500);
            await s.gs.goto('Search & Connect');
            await s.gs.enter('Search');
            // Result texts of OpenIpcApfpvTransport::advanceMenuSearchOrConnect().
            const menu = await s.gs.waitFor('search result', async () =>
            {
                const m = await s.gs.menu();
                return m.lines.some((l) => /Connected on channel|camera found|Connect a WiFi adapter/.test(l)) ? m : null;
            }, 60000, 1000);
            const found = menu.lines.find((l) => /Connected on channel/.test(l));
            const match = found ? /Connected on channel (\d+)/.exec(found) : null;
            assert(match && Number(match[1]) === joined.channel, `search result: ${menu.lines.join(' | ')} (camera on ${joined.channel})`);
            await s.gs.closeMenu();
            await s.waitOpenIpcVideo();
            return `rejoined from channel ${wrong} to ${joined.channel} ${seconds} s after the start`;
        },
    },
    {
        name: 'apfpv-camera-channel',
        description: 'Wifi Channel moves the camera\'s access point; the GS follows (camera ping check passes) and video resumes; then back',
        firmware: 'apfpv',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            const original = (await s.waitApfpvJoined()).channel;
            const target = original === 157 ? 165 : 157;
            // Selects channel in the Wifi Channel list and waits for the station on it and
            // for live video; returns the seconds that took.
            const move = async (channel) =>
            {
                await s.gs.openMainMenu();
                await s.gs.enter('Wifi Channel');
                await s.gs.enter(new RegExp(`^${channel}\\b`));
                await s.gs.closeMenu();
                const started = Date.now();
                await s.waitApfpvJoined(channel, 60000);
                await s.waitOpenIpcVideo();
                // air_man_ap pings the GS after the switch and reverts when that fails:
                // the station must still be on channel a few seconds later.
                await sleep(5000);
                const joined = await s.waitApfpvJoined(0, 5000);
                assert(joined.channel === channel, `camera went back to channel ${joined.channel} after the switch to ${channel}`);
                return ((Date.now() - started) / 1000).toFixed(1);
            };
            let moved = false;
            try
            {
                moved = true;
                const there = await move(target);
                const back = await move(original);
                moved = false;
                return `${original} -> ${target} in ${there} s, back in ${back} s`;
            }
            finally
            {
                if (moved)
                {
                    // Best effort: the camera back on its channel for the following tests.
                    await move(original).catch((e) => console.log(`     camera not back on channel ${original}: ${e.message}`));
                }
            }
        },
    },
    {
        name: 'openipc-record-playback',
        description: 'G records an MP4 (starting at a requested keyframe) with its duration; Playback plays it in real time; live video resumes',
        run: async (s) =>
        {
            await s.setMode(OPENIPC);
            // "[ ] 2026-12-20-20-46-27 (15673 KB)" -> "2026-12-20-20-46-27"
            const entry = (l) => l.replace(/^\[[ *]\]\s*/, '').replace(/\s*\(\d+ KB\)\s*$/, '').trim();
            // The page is captured while it is drawn: read it until two captures agree, so
            // a partly drawn list does not hide existing entries.
            const playbackLines = async () =>
            {
                let previous = null;
                return s.gs.waitFor('Playback list', async () =>
                {
                    const m = await s.gs.menu();
                    const lines = m.visible && /Playback$/.test(m.title) ? JSON.stringify(m.lines) : null;
                    const stable = lines !== null && lines === previous && m.lines.length > 0;
                    previous = lines;
                    return stable ? m.lines : null;
                }, 5000, 250);
            };
            await s.gs.goto('Ground Station', 'Playback');
            const before = new Set((await playbackLines()).map(entry));
            await s.gs.closeMenu();
            await s.waitOpenIpcVideo();
            await s.gs.key('G');
            await s.gs.waitFor('recording started', async () => (await s.gs.snapshot()).recording, 3000, 100);
            await sleep(6000);
            assert((await s.gs.snapshot()).recording, 'the recording stopped by itself before the second G');
            await s.gs.key('G');
            // Stopping finalizes the file (duration patched, descriptor closed).
            await s.gs.waitFor('recording stopped', async () => !(await s.gs.snapshot()).recording, 5000, 100);
            await s.gs.goto('Ground Station', 'Playback');
            const top = entry((await playbackLines())[0]);
            assert(top !== '' && !before.has(top), `no new recording in Playback (top entry: ${top})`);
            const newest = top;
            await s.gs.enter(newest);
            const status = await s.gs.waitFor('playback start', async () =>
            {
                const p = (await s.gs.snapshot()).playback;
                assert(!p.broken, `playback broken: ${p.message}`);
                return p.active && p.current_ms > 0 ? p : null;
            }, 10000, 250);
            // Live video is suspended while the file plays, so from here the counter
            // counts playback pictures only.
            const framesBefore = (await s.gs.snapshot()).video.external_frames_shown;
            const file = status.source_path.split('/').pop();
            assert(file.toLowerCase() === `${newest}.mp4`.toLowerCase(),
                   `playback source ${status.source_path} is not the new recording ${newest}`);
            // 6 s between the G presses. The test cameras' GOP is 10 s: a recording that waited
            // for a regular keyframe would usually come out much shorter or empty, so ~6 s
            // points to the requested keyframe (it does not prove the request was sent).
            assert(status.total_ms >= 4500 && status.total_ms <= 6800, `recording length ${status.total_ms} ms (expected ~6 s)`);
            // Each position is dated at the middle of its snapshot round trip, so a slow
            // adb link or a loaded host does not count as playback time.
            const timed = async () =>
            {
                const sent = Date.now();
                const playback = (await s.gs.snapshot()).playback;
                return { playback, t: (sent + Date.now()) / 2 };
            };
            const early = await timed();
            await sleep(3000);
            const late = await timed();
            const later = late.playback;
            const rate = (later.current_ms - early.playback.current_ms) / (late.t - early.t);
            assert(rate > 0.7 && rate < 1.3, `playback runs at ${rate.toFixed(2)}x`);
            const shown = (await s.gs.snapshot()).video.external_frames_shown - framesBefore;
            assert(shown >= 60, `playback drew only ${shown} pictures in ~3 s`);
            // At the end the player holds the last picture (paused) until it is left.
            await s.gs.waitFor('playback end', async () =>
            {
                const p = (await s.gs.snapshot()).playback;
                assert(!p.broken, `playback broken: ${p.message}`);
                assert(p.active && p.source_path === status.source_path, 'playback ended without holding the last picture');
                return p.speed === 0 && p.current_ms >= status.total_ms - 500 ? p : null;
            }, 15000, 500);
            await s.gs.key('ENTER');
            await s.gs.waitFor('playback stopped', async () => !(await s.gs.snapshot()).playback.active, 5000, 250);
            await s.gs.closeMenu();
            await s.waitOpenIpcVideo();
            return `${newest}: ${status.total_ms} ms, ${rate.toFixed(2)}x`;
        },
    },
    {
        name: 'raw-video',
        description: 'RAW mode still receives the esp32-cam-fpv air unit',
        cameras: ['esp32'],
        run: async (s) =>
        {
            await s.setMode(RAW);
            const stats = await s.waitRawVideo();
            return `RSSI ${stats.rssi_dbm_interface_0} dBm`;
        },
    },
    {
        name: 'mode-switching',
        description: 'OpenIPC (of --firmware) <-> RAW switching keeps both receivers working',
        cameras: ['openipc', 'esp32'],
        run: async (s) =>
        {
            for (let i = 0; i < 2; i++)
            {
                await s.setMode(OPENIPC);
                await s.waitOpenIpcVideo();
                await s.setMode(RAW);
                await s.waitRawVideo();
            }
        },
    },
];

// How long the suite waits for a camera before it asks for it to be started.
const CAMERA_WAIT_MS = 120000;

//===================================================================================
//===================================================================================
// Waits up to CAMERA_WAIT_MS for video from each camera the selected tests need; returns
// the request to start the missing ones ('' when all were found).
async function findCameras(steps, selected, options)
{
    const needed = new Set(selected.flatMap((t) => t.cameras || ['openipc']));
    const missing = [];
    if (needed.has('openipc'))
    {
        console.log(`waiting up to ${CAMERA_WAIT_MS / 1000} s for the OpenIPC camera (${options.firmware} firmware)...`);
        try
        {
            await steps.setMode(OPENIPC);
            await steps.waitOpenIpcVideo(CAMERA_WAIT_MS);
        }
        catch (err)
        {
            missing.push(`the OpenIPC camera with ${options.firmware} firmware (${err.message})`);
        }
    }
    if (needed.has('esp32'))
    {
        console.log(`waiting up to ${CAMERA_WAIT_MS / 1000} s for the esp32-cam-fpv air unit...`);
        try
        {
            await steps.setMode(RAW);
            await steps.waitRawVideo(CAMERA_WAIT_MS);
        }
        catch (err)
        {
            missing.push(`the esp32-cam-fpv air unit (${err.message})`);
        }
    }
    return missing.length ? `CAMERA NOT FOUND: start ${missing.join(' and ')}, then run the suite again` : '';
}

//===================================================================================
//===================================================================================
// Runs the selected tests and prints a summary; exit code 1 on any failure, 2 when a
// camera the tests need was not found.
async function main()
{
    const options = parseOptions(process.argv.slice(2));
    if (options.list)
    {
        for (const test of TESTS)
        {
            console.log(`${test.name.padEnd(26)} ${(test.firmware || 'any').padEnd(6)} ${test.description}`);
        }
        return;
    }
    // The selection is checked before the device is contacted, so a typo is reported as
    // such and not as a connection problem.
    const forFirmware = (t) => !t.firmware || t.firmware === options.firmware;
    if (options.only)
    {
        const unknown = options.only.filter((name) => !TESTS.some((t) => t.name === name));
        if (unknown.length)
        {
            throw new Error(`unknown test name(s): ${unknown.join(', ')} (see --list)`);
        }
        const other = options.only.filter((name) => !forFirmware(TESTS.find((t) => t.name === name)));
        if (other.length)
        {
            throw new Error(`not for --firmware ${options.firmware}: ${other.join(', ')} (see --list)`);
        }
    }
    OPENIPC = OPENIPC_MODES[options.firmware];
    const selected = TESTS.filter((t) => forFirmware(t) && (!options.only || options.only.includes(t.name)) && !(options.noCamera && t.needsCamera));
    if (selected.length === 0)
    {
        throw new Error('no test selected (--only / --no-camera filter out everything)');
    }
    console.log(`camera firmware ${options.firmware}: OpenIPC mode "${OPENIPC}", ${selected.length} tests`);
    const adb = new Adb(options.adb, options.serial);
    adb.forwardMcp();
    const gs = new Gs();
    const steps = new Steps(gs, adb, options);
    const injector = new TelemetryInjector(options.camera, options.telemetryPort);
    // The tests restart the app and switch modes, which would end a running recording.
    if ((await gs.snapshot()).recording)
    {
        throw new Error('a ground recording is running: stop it (G) before the device tests');
    }
    steps.backupSettings();
    // Ctrl+C: put the settings back before leaving (a killed process cannot; the next
    // run then restores the copy it finds).
    process.once('SIGINT', () =>
    {
        console.log('interrupted: restoring the settings');
        injector.stop();
        steps.restoreSettings().finally(() => process.exit(130));
    });
    let failed = 0;
    let ran = 0;
    try
    {
        const missing = await findCameras(steps, selected, options);
        if (missing)
        {
            console.log(missing);
            process.exitCode = 2;
            return;
        }
        for (const test of selected)
        {
            const started = Date.now();
            ran++;
            try
            {
                const detail = await test.run(steps, injector);
                console.log(`PASS ${test.name} (${((Date.now() - started) / 1000).toFixed(1)} s)${detail ? ': ' + detail : ''}`);
            }
            catch (err)
            {
                failed++;
                console.log(`FAIL ${test.name}: ${err.message}`);
                try
                {
                    await steps.recover();
                }
                catch (e)
                {
                    // The following tests would run on the state this one left: stop here.
                    console.log(`     recovery after ${test.name} failed: ${e.message}; remaining tests not run`);
                    break;
                }
            }
        }
    }
    finally
    {
        injector.stop();
        await steps.restoreSettings();
    }
    const skipped = selected.length - ran;
    console.log(`${ran - failed}/${selected.length} passed${skipped ? `, ${skipped} not run` : ''}`);
    process.exitCode = failed || skipped ? 1 : 0;
}

main().catch((err) =>
{
    console.error(err.stack || err.message);
    process.exitCode = 1;
});
