// Drives a running headset GS (Oculus Go / Quest / Android) through its embedded MCP
// server (port 17654, forwarded over adb) for the device test suite. No dependencies
// beyond Node.js.
//
// As a command line tool:
//   node gs_device.js snap                     full snapshot JSON
//   node gs_device.js menu                     menu title, selection and lines
//   node gs_device.js keys ENTER DOWN ...      presses keys
//   node gs_device.js goto "Ground Station" "Playback"
//                                              opens the main menu, then each item by label
'use strict';

const net = require('net');
const childProcess = require('child_process');

const MCP_PORT = 17654;
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

//===================================================================================
//===================================================================================
// adb wrapper bound to one device serial.
class Adb
{
    constructor(adbPath, serial)
    {
        this.adbPath = adbPath;
        this.serial = serial;
    }

    run(args, options = {})
    {
        const full = this.serial ? ['-s', this.serial, ...args] : args;
        return childProcess.execFileSync(this.adbPath, full, { encoding: 'utf8', timeout: options.timeout || 60000 });
    }

    forwardMcp()
    {
        this.run(['forward', `tcp:${MCP_PORT}`, `tcp:${MCP_PORT}`]);
    }

    pidOf(packageName)
    {
        try
        {
            return this.run(['shell', 'pidof', packageName]).trim();
        }
        catch (e)
        {
            return '';
        }
    }
}

//===================================================================================
//===================================================================================
// One MCP request/response exchange over a fresh connection (initialize, then call).
function mcpCall(method, params, timeoutMs = 15000)
{
    return new Promise((resolve, reject) =>
    {
        const sock = net.connect(MCP_PORT, '127.0.0.1');
        let buffer = '';
        const pending = [];
        const timer = setTimeout(() =>
        {
            sock.destroy();
            reject(new Error(`MCP ${method} timed out`));
        }, timeoutMs);
        const deliver = (obj) =>
        {
            const next = pending.shift();
            if (next)
            {
                next(obj);
            }
        };
        sock.on('data', (data) =>
        {
            buffer += data.toString();
            let index;
            while ((index = buffer.indexOf('\n')) >= 0)
            {
                const line = buffer.slice(0, index);
                buffer = buffer.slice(index + 1);
                if (line.trim())
                {
                    deliver(JSON.parse(line));
                }
            }
            if (buffer.trim())
            {
                try
                {
                    const obj = JSON.parse(buffer);
                    buffer = '';
                    deliver(obj);
                }
                catch (e)
                {
                    // Incomplete response: wait for more data.
                }
            }
        });
        sock.on('error', (err) =>
        {
            clearTimeout(timer);
            reject(err);
        });
        const request = (id, m, p) => new Promise((r) =>
        {
            pending.push(r);
            sock.write(JSON.stringify({ jsonrpc: '2.0', id, method: m, params: p }) + '\n');
        });
        (async () =>
        {
            await request(1, 'initialize', {});
            const response = await request(2, method, params);
            clearTimeout(timer);
            sock.end();
            const result = response.result;
            resolve(result && result.structuredContent ? result.structuredContent : (result || response));
        })().catch((err) =>
        {
            clearTimeout(timer);
            reject(err);
        });
    });
}

//===================================================================================
//===================================================================================
// High-level GS control: snapshots, keys and label-based menu navigation.
class Gs
{
    async snapshot()
    {
        return mcpCall('tools/call', { name: 'gs_get_snapshot', arguments: {} });
    }

    // Presses one key and waits until it reached the menu. A focus loss (the RAW mode
    // re-enumerates the USB adapter, which restarts the activity) drops queued keys by
    // design; a press whose key down never reached ImGui is sent again.
    async key(name)
    {
        for (let attempt = 0; attempt < 5; attempt++)
        {
            const before = await this.snapshot();
            if (!before.synthetic_input_enabled)
            {
                await sleep(500);
                continue;
            }
            const result = await mcpCall('tools/call', { name: 'gs_press_key', arguments: { key: name } });
            if (result && result.error)
            {
                await sleep(500);
                continue;
            }
            let after;
            const end = Date.now() + 3000;
            do
            {
                await sleep(40);
                after = await this.snapshot();
            } while (after.pending_injected_keys > 0 && Date.now() < end);
            if (after.delivered_injected_keys > before.delivered_injected_keys)
            {
                // The key up went out with the last transition; let one frame handle it.
                await sleep(60);
                return;
            }
            await sleep(500);
        }
        throw new Error(`key ${name} was not delivered`);
    }

    async keys(...names)
    {
        for (const name of names)
        {
            await this.key(name);
        }
    }

    // Queues bytes as if the GS telemetry UART received them (uplink tests).
    async injectTelemetry(bytes)
    {
        return mcpCall('tools/call', { name: 'gs_inject_telemetry', arguments: { hex: Buffer.from(bytes).toString('hex') } });
    }

    async menu()
    {
        return (await this.snapshot()).menu;
    }

    // Presses ESCAPE until the menu is closed.
    async closeMenu()
    {
        for (let i = 0; i < 10; i++)
        {
            if (!(await this.menu()).visible)
            {
                return;
            }
            await this.key('ESCAPE');
            await sleep(150);
        }
        throw new Error('menu does not close');
    }

    // Closes any menu and opens the main menu.
    async openMainMenu()
    {
        await this.closeMenu();
        await this.key('ENTER');
        await sleep(200);
        const menu = await this.menu();
        if (!menu.visible)
        {
            throw new Error('main menu did not open');
        }
        return menu;
    }

    // Index of the first menu line matching label (string prefix after the marker, or RegExp).
    static findLine(menu, label)
    {
        return menu.lines.findIndex((line) =>
        {
            const text = line.replace(/^\[[ *]\]\s*/, '').replace(/^<>/, '').trim();
            return label instanceof RegExp ? label.test(text) : text.startsWith(label);
        });
    }

    // Index of the selected ("[*]") line, or -1.
    static selectedLine(menu)
    {
        return menu.lines.findIndex((line) => line.startsWith('[*]'));
    }

    // Moves the selection to the item matching label and verifies it. Long pages only
    // capture the lines on screen (a scrolled window), so this steps by the visible
    // lines and scrolls towards items that are not shown.
    async select(label)
    {
        let direction = 'DOWN';
        let lastSelected = -1;
        let menu = await this.menu();
        for (let step = 0; step < 80; step++)
        {
            const selected = Gs.selectedLine(menu);
            const target = Gs.findLine(menu, label);
            if (selected >= 0 && selected === target)
            {
                return menu;
            }
            if (target >= 0 && selected >= 0)
            {
                const delta = target - selected;
                for (let i = 0; i < Math.abs(delta); i++)
                {
                    await this.key(delta > 0 ? 'DOWN' : 'UP');
                }
            }
            else
            {
                // Not on screen: scroll; reverse once the selection stops moving.
                if (menu.selected_item === lastSelected)
                {
                    direction = direction === 'DOWN' ? 'UP' : 'DOWN';
                }
                lastSelected = menu.selected_item;
                await this.key(direction);
            }
            await sleep(100);
            menu = await this.menu();
        }
        throw new Error(`could not select ${label} in "${menu.title}": ${JSON.stringify(menu.lines)}`);
    }

    // Selects an item and activates it with ENTER.
    async enter(label)
    {
        await this.select(label);
        await this.key('ENTER');
        await sleep(250);
        return this.menu();
    }

    // Opens the main menu and enters each item of path in turn.
    async goto(...path)
    {
        let menu = await this.openMainMenu();
        for (const label of path)
        {
            menu = await this.enter(label);
        }
        return menu;
    }

    // The text after the label of a "Label: value" item, or null.
    static value(menu, label)
    {
        const index = Gs.findLine(menu, label);
        if (index < 0)
        {
            return null;
        }
        const line = menu.lines[index].replace(/^\[[ *]\]\s*/, '').replace(/^<>/, '');
        const colon = line.indexOf(':');
        return colon >= 0 ? line.slice(colon + 1).trim() : line;
    }

    // Polls fn() until it returns a truthy value or the timeout passes.
    async waitFor(description, fn, timeoutMs, intervalMs = 500)
    {
        const end = Date.now() + timeoutMs;
        let last;
        while (Date.now() < end)
        {
            last = await fn();
            if (last)
            {
                return last;
            }
            await sleep(intervalMs);
        }
        throw new Error(`timed out waiting for ${description}`);
    }
}

module.exports = { Adb, Gs, mcpCall, sleep, MCP_PORT };

if (require.main === module)
{
    (async () =>
    {
        const [command, ...args] = process.argv.slice(2);
        const gs = new Gs();
        if (command === 'snap')
        {
            console.log(JSON.stringify(await gs.snapshot(), null, 1));
        }
        else if (command === 'menu' || command === 'goto')
        {
            const menu = command === 'goto' ? await gs.goto(...args) : await gs.menu();
            console.log(`${menu.title} | selected ${menu.selected_item} | visible ${menu.visible}`);
            console.log(menu.lines.join('\n'));
        }
        else if (command === 'keys')
        {
            await gs.keys(...args);
        }
        else if (command === 'inject-telemetry')
        {
            console.log(JSON.stringify(await gs.injectTelemetry(Buffer.from(args.join(''), 'hex'))));
        }
        else
        {
            console.log('usage: node gs_device.js snap | menu | keys K... | goto LABEL... | inject-telemetry HEX');
            process.exitCode = 2;
        }
    })().catch((err) =>
    {
        console.error(err.message);
        process.exitCode = 1;
    });
}
