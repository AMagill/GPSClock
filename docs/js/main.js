const config = new ClockConfig();

const buttonConnect    = document.getElementById('connect');
const buttonDisconnect = document.getElementById('disconnect');
const buttonSave       = document.getElementById('save');
const labelTime        = document.getElementById('time');
const labelTimeAcc     = document.getElementById('time-accuracy');
const inputTzOffset    = document.getElementById('tz-offset');
const buttonTzDetect   = document.getElementById('tz-detect');
const selectDstPreset  = document.getElementById('dst-preset');
const inputDstAmount   = document.getElementById('dst-amount');
const dstRuleRows      = document.querySelectorAll('.dst-rule');
const inputBrightness  = document.getElementById('brightness');
const textAreaLog      = document.getElementById('log');


// Builds the fields for one daylight saving rule, like "Second Sunday of March at 02:00"
function makeRuleEditor(container) {
	const select = (names, first) => {
		const s = document.createElement('select');
		names.forEach((name, i) => s.add(new Option(name, i + first)));
		container.appendChild(s);
		return s;
	};
	const text = (t) => container.appendChild(document.createTextNode(t));

	const editor = {};
	editor.week    = select(['First', 'Second', 'Third', 'Fourth', 'Last'], 1);
	editor.weekday = select(['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'], 0);
	text(' of ');
	editor.month   = select(['January', 'February', 'March', 'April', 'May', 'June', 'July',
		'August', 'September', 'October', 'November', 'December'], 1);
	text(' at ');
	editor.time    = document.createElement('input');
	editor.time.type = 'time';
	container.appendChild(editor.time);
	editor.fields  = [editor.week, editor.weekday, editor.month, editor.time];

	editor.show = (rule) => {
		editor.week.value    = rule.week;
		editor.weekday.value = rule.weekday;
		editor.month.value   = rule.month;
		const m = ((rule.minute % 1440) + 1440) % 1440;
		editor.time.value    = String(Math.floor(m / 60)).padStart(2, '0') + ':' + String(m % 60).padStart(2, '0');
		editor.minute        = rule.minute;  // In case it's outside one day, which the time field can't show
		editor.shownTime     = editor.time.value;
	};
	editor.read = () => {
		const [h, m] = editor.time.value.split(':').map(Number);
		const edited = editor.time.value && editor.time.value !== editor.shownTime;
		const minute = edited ? h * 60 + m : editor.minute;
		return {month: Number(editor.month.value), week: Number(editor.week.value),
			weekday: Number(editor.weekday.value), minute};
	};
	return editor;
}

const dstStart = makeRuleEditor(document.getElementById('dst-start'));
const dstEnd   = makeRuleEditor(document.getElementById('dst-end'));
const timeZoneFields = [inputTzOffset, buttonTzDetect, selectDstPreset, inputDstAmount, ...dstStart.fields, ...dstEnd.fields];
let timeZone = null;  // As last shown

function showTimeZone(tz) {
	timeZone = tz;
	inputTzOffset.value   = tz.stdOffsetMin / 60;
	selectDstPreset.value = TimeZoneRules.matchPreset(tz);
	inputDstAmount.value  = tz.dstOffsetMin;
	dstStart.show(tz.start);
	dstEnd.show(tz.end);
	dstRuleRows.forEach((row) => row.classList.toggle('shown', tz.dstOffsetMin !== 0));
}

function readTimeZone() {
	const stdOffsetMin = Math.round(parseFloat(inputTzOffset.value) * 60);
	const preset = selectDstPreset.value;
	if (preset === 'none') {
		return {...timeZone, stdOffsetMin, dstOffsetMin: 0};
	}
	if (preset === 'custom') {
		const amount = parseInt(inputDstAmount.value);
		return {stdOffsetMin, dstOffsetMin: Number.isNaN(amount) ? 60 : amount, start: dstStart.read(), end: dstEnd.read()};
	}
	return TimeZoneRules.applyPreset(preset, stdOffsetMin);
}

async function sendTimeZone(tz) {
	if (!TimeZoneRules.valid(tz)) {
		config._log('Invalid time zone: ' + JSON.stringify(tz));
		showTimeZone(timeZone);
		return;
	}
	showTimeZone(tz);
	await config.setValue('TimeZone', tz);
}

function enableTimeZoneFields(enabled) {
	timeZoneFields.forEach((field) => field.disabled = !enabled);
}

inputTzOffset.onchange   = () => sendTimeZone(readTimeZone());
selectDstPreset.onchange = () => sendTimeZone(readTimeZone());
for (const field of [inputDstAmount, ...dstStart.fields, ...dstEnd.fields]) {
	field.onchange = () => {
		selectDstPreset.value = 'custom';
		sendTimeZone(readTimeZone());
	};
}

buttonTzDetect.onclick = function(event) {
	try {
		sendTimeZone(TimeZoneRules.detect());
	} catch (error) {
		config._log("Couldn't use this computer's time zone: " + error.message);
	}
};

enableTimeZoneFields(false);
buttonDisconnect.disabled = true;

if (!('bluetooth' in navigator)) {
	buttonConnect.disabled = true;
	document.getElementById('ble-warning').style.display = 'block';
}

config._log = function(...messages) {
	console.log(...messages);
	textAreaLog.value += messages.join(' ') + '\n';
	textAreaLog.scrollTop = textAreaLog.scrollHeight;
}

config._onGotValue = function(name, value) {
	if (name === 'Time') {
		labelTime.innerText = value;
	} else if (name === 'TimeAccuracy') {
		if (value > 1000000) {
			value = Math.round(value / 1000000) + 'ms';
		} else if (value > 1000) {
			value = Math.round(value / 1000) + 'us';
		} else {
			value = value + 'ns';
		}
		labelTimeAcc.innerText = "±" + value;
	} else if (name === 'TimeZone') {
		showTimeZone(value);
	} else if (name === 'Brightness') {
		inputBrightness.value = value;
	}
};

config._onDisconnected = function() {
	buttonConnect.disabled    = false;
	buttonDisconnect.disabled = true;
	buttonSave.disabled       = true;
	labelTime.innerText       = '';
	labelTimeAcc.innerText    = '';
	enableTimeZoneFields(false);
	inputBrightness.disabled  = true;
};

buttonConnect.onclick = function(event) {
	buttonConnect.disabled = true;
	config.connect()
		.then(() => {
			buttonDisconnect.disabled = false;
			buttonSave.disabled       = false;
			enableTimeZoneFields(config.hasTimeZoneConfig());
			inputBrightness.disabled  = false;
		})
		.catch((error) => {
			config._log('Error: ' + error);
			buttonConnect.disabled = false;
		});
};

buttonDisconnect.onclick = function(event) {
	config.disconnect();
};

inputBrightness.oninput = async function(event) {
	const brightness = Math.min(Math.max(inputBrightness.value, 0), 127);
	await config.setValue('Brightness', brightness);
}

buttonSave.onclick = function(event) {
	config.sendCommandSave();
}