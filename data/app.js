function setText(id, value) {
    document.getElementById(id).textContent = value ?? '-';
}

function setConnection(ok, text) {
    document.getElementById('connection').className = 'badge ' + (ok ? 'on' : 'off');
    setText('connection-text', text);
}

const MQTT_TEXT = {
    connected: 'MQTT connected',
    disconnected: 'MQTT disconnected',
    not_configured: 'MQTT not configured'
};

function flapClockText(clock) {
    if (clock.synced_at) return `synchronised at ${clock.synced_at}`;
    if (clock.key_proven) return 'synchronisation pending';
    return 'waiting for enough hourly clock reports (up to 9 hours)';
}

function petLine(pet) {
    const line = document.createElement('p');
    const name = document.createElement('strong');
    name.textContent = `${pet.name} : `;
    line.append(name, pet.location);
    if (pet.chip) line.append(element('span', {className: 'muted'}, ` (chip ${pet.chip})`));
    return line;
}

function element(tag, attributes, ...children) {
    const node = Object.assign(document.createElement(tag), attributes);
    node.append(...children);
    return node;
}

// A chip read from the flap that no pet has yet: naming it adds the pet.
function newChipRow(chip) {
    return element('form', {method: 'POST', action: '/pets', className: 'new-chip'},
        element('span', {}, `New chip ${chip}`),
        element('input', {type: 'hidden', name: 'chip', value: chip}),
        element('input', {name: 'name', placeholder: 'Pet name', required: true, maxLength: 31}),
        element('button', {type: 'submit', className: 'btn btn-light btn-small'}, 'Add this pet'));
}

let shownChips = '';

// Rebuilt only on a change, and never while a name is being typed.
function showNewChips(chips) {
    const list = document.getElementById('new-chips');
    const content = JSON.stringify(chips);
    if (content === shownChips || list.contains(document.activeElement)) return;
    shownChips = content;
    list.replaceChildren(...chips.map(newChipRow));
}

const NOT_A_PET = 9;

// A passage of the flap with the form that names its chip or tells its direction.
function passageRow(passage, pets) {
    const select = element('select', {name: 'slot'}, element('option', {value: ''}, 'Choose a pet'));
    for (let slot = 1; slot <= 8; slot++) {
        const pet = pets.find(p => p.slot === slot);
        select.append(element('option', {value: slot}, pet ? pet.name : `Pet ${slot}`));
    }
    select.append(element('option', {value: NOT_A_PET}, 'Not a pet'),
        element('option', {value: 0}, 'Forget this chip'));
    if (passage.ignored) select.value = NOT_A_PET;
    else if (passage.slot) select.value = passage.slot;
    const button = (value, label, disabled = false) => element('button',
        {type: 'submit', name: 'action', value, disabled, className: 'btn btn-light btn-small'}, label);
    // the direction bytes of other records mean nothing: only a named pet calibrates them
    const unnamed = !passage.slot;
    const who = passage.ignored ? 'Not a pet' : passage.pet ?? 'Unknown chip';
    const record = passage.record > 1 ? `, record ${passage.record}` : '';
    const direction = {in: 'came in', out: 'went out'}[passage.direction] ?? 'direction unknown';
    return element('div', {className: passage.ignored ? 'passage ignored' : 'passage'},
        element('p', {},
            element('strong', {}, `${passage.time ?? '--:--:--'} ${who}`),
            passage.ignored ? ' ' : ` - ${direction} `,
            element('span', {className: 'muted'},
                `(chip ${passage.chip_number ?? passage.chip}, code ${passage.code}${record})`)),
        element('form', {method: 'POST', action: '/passage'},
            element('input', {type: 'hidden', name: 'id', value: passage.id}),
            select, button('pet', 'Name chip'), button('out', 'It went out', unnamed),
            button('in', 'It came in', unnamed)));
}

function showCalibration(calibration) {
    const lines = calibration.directions.map(d => `Record ${d.record}: going out ${d.out}, coming in ${d.in}`)
        .concat(calibration.chips.map(c => `Chip ${c.chip} (record ${c.record}): ${c.pet ?? 'not a pet'}`));
    if (lines.length) lines.unshift(`Flap session ${calibration.session}`);
    if (calibration.readable.length) {
        lines.unshift(`Chip numbers readable (session ${calibration.key_session}): `
            + `record ${calibration.readable.join(' and ')}`);
    }
    document.getElementById('calibration').replaceChildren(
        ...(lines.length ? lines : ['Nothing named yet']).map(text => element('div', {}, text)));
}

let shownPassages = '';

// Rebuilt only on a change, and never while a choice is being made.
function showPassages(s) {
    const list = document.getElementById('passages');
    const content = JSON.stringify([s.passages, s.pets.map(p => [p.slot, p.name])]);
    if (content === shownPassages || list.contains(document.activeElement)) return;
    shownPassages = content;
    if (s.passages.length) list.replaceChildren(...s.passages.map(p => passageRow(p, s.pets)));
    else list.textContent = 'Nothing since the hub started';
}

let listening = false;

function showListening(on) {
    const button = document.getElementById('listen-button');
    setText('listen-state', on ? 'listening, nothing is sent to the flap' : 'off, this hub answers the flap');
    button.value = on ? 'off' : 'on';
    button.textContent = on ? 'Stop listening' : 'Start listening';
    button.disabled = false;
    // the log is the point of this mode: open it once, when the mode is first seen
    if (on && !listening) document.getElementById('debug').open = true;
    listening = on;
}

function showStatus(s) {
    setConnection(s.mqtt === 'connected', MQTT_TEXT[s.mqtt]);
    showListening(s.listening);
    setText('firmware', s.firmware);
    setText('time', s.time ?? 'waiting for NTP');
    setText('session', s.session
        ? `${s.session.id} - ${s.session.verified ? 'key verified' : 'key not verified yet'}`
        : 'waiting for the flap');
    setText('flap-clock', flapClockText(s.flap_clock));
    setText('lock-mode', s.lock_mode);
    setText('command-status', s.command_status);
    setText('battery', s.battery ? `${s.battery.volts.toFixed(2)} V (${s.battery.pct} %)` : 'waiting');
    setText('last-event', s.last_event);
    const pets = document.getElementById('pets');
    if (s.pets.length) pets.replaceChildren(...s.pets.map(petLine));
    else pets.textContent = 'No pet configured';
    showNewChips(s.new_chips);
    showPassages(s);
    showCalibration(s.calibration);
}

async function refreshStatus() {
    try {
        const response = await fetch('/api/status', {cache: 'no-store'});
        if (!response.ok) throw new Error(response.status);
        showStatus(await response.json());
    } catch (e) {
        setConnection(false, 'Hub unreachable');
    }
}

function radioText(r) {
    if (!r.started) return 'Radio not started yet (about 10 s after the Wi-Fi connection)';
    const signal = r.frames ? `, last signal ${r.last_rssi} dBm` : '';
    return `Channel ${r.channel} - received ${r.frames} (dropped ${r.dropped})${signal} - `
        + `sent ${r.tx_done} (failed ${r.tx_failed})`;
}

function logLine(line) {
    const count = line.count > 1 ? ` (x${line.count})` : '';
    return `${line.time ?? '--:--:--'}  ${line.text}${count}`;
}

// The hub only holds its latest lines: the page keeps all those it receives.
const MAX_LINES = 5000;
const kept = new Map();    // oldest first, by boot of the hub and line number
let lastBoot = null, nextLine = 0;

function keepLines(log) {
    const note = text => kept.set(`note:${log.boot}:${log.first}`, {text: `---- ${text} ----`, count: 1});
    if (log.boot !== lastBoot) {
        if (lastBoot !== null) note('hub restarted');
        lastBoot = log.boot;
    } else if (log.first > nextLine) {
        note(`${log.first - nextLine} lines missed`);
    }
    // a line already received is updated in place: its count may have grown
    log.lines.forEach((line, i) => kept.set(`${log.boot}:${log.first + i}`, line));
    nextLine = log.first + log.lines.length;
    for (const key of kept.keys()) {
        if (kept.size <= MAX_LINES) break;
        kept.delete(key);
    }
}

const keptLines = () => Array.from(kept.values(), logLine);

function saveLog() {
    const file = new Blob([keptLines().join('\n') + '\n'], {type: 'text/plain'});
    const link = element('a', {href: URL.createObjectURL(file), download: 'unsure-hub-log.txt'});
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 10000);    // after the download started
}

const debug = document.getElementById('debug');
let clearings = 0;    // a log requested before the latest clearing is out of date

function showLog() {
    setText('log', keptLines().reverse().join('\n') || 'Nothing yet');
}

// Only fetched while the log is open or the hub is listening; newest line first.
async function refreshLog() {
    if (!debug.open && !listening) return;
    const asked = clearings;
    try {
        const response = await fetch('/api/log', {cache: 'no-store'});
        if (!response.ok) throw new Error(response.status);
        const log = await response.json();
        if (asked !== clearings) return;
        // the time shows that the log is alive even when nothing new arrives
        setText('radio', `${radioText(log.radio)} - updated ${new Date().toLocaleTimeString()}`);
        keepLines(log);
        showLog();
    } catch (e) {
        setText('radio', 'Hub unreachable');
    }
}

// Empties the log of the hub, then the lines kept here: else the next request brings them back.
async function clearLog() {
    if (!confirm('Clear the log? Save it first to keep it.')) return;
    try {
        const response = await fetch('/log/clear', {method: 'POST'});
        if (!response.ok) throw new Error(response.status);
    } catch (e) {
        alert('The log could not be cleared.');
        return;
    }
    clearings++;
    kept.clear();
    lastBoot = null;    // the lines cleared before they were received are not missed ones
    showLog();
    refreshLog();
}

debug.addEventListener('toggle', refreshLog);
document.getElementById('save-log').addEventListener('click', saveLog);
document.getElementById('clear-log').addEventListener('click', clearLog);
document.getElementById('listen').addEventListener('submit', event => {
    if (listening && !confirm('Is the other hub unplugged? This one will answer the flap again.')) {
        event.preventDefault();
    }
});
document.getElementById('reset-calibration').addEventListener('submit', event => {
    if (!confirm('Forget every chip name and direction?')) event.preventDefault();
});
refreshStatus();
setInterval(refreshStatus, 10000);
setInterval(refreshLog, 3000);
