const config = new ClockConfig();

const buttonConnect    = document.getElementById('connect');
const buttonDisconnect = document.getElementById('disconnect');
const buttonSave       = document.getElementById('save');
const labelTime        = document.getElementById('time');
const labelTimeAcc     = document.getElementById('time-accuracy');
const inputTimeZone    = document.getElementById('timezone');
const inputBrightness  = document.getElementById('brightness');
const inputWifiSsid    = document.getElementById('wifi-ssid');
const inputWifiPass    = document.getElementById('wifi-password');
const inputPosLat      = document.getElementById('pos-lat');
const inputPosLon      = document.getElementById('pos-lon');
const inputPosAlt      = document.getElementById('pos-alt');
const inputPosValid    = document.getElementById('pos-valid');
const textAreaLog      = document.getElementById('log');

const CM_PER_FOOT = 30.48;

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
		inputTimeZone.value = value;
	} else if (name === 'Brightness') {
		inputBrightness.value = value;
	} else if (name === 'WifiSsid') {
		inputWifiSsid.value = value;
	} else if (name === 'WifiPass') {
		inputWifiPass.value = value;
	} else if (name === 'PosLatE7') {
		inputPosLat.value = (value / 1e7).toFixed(7);
	} else if (name === 'PosLonE7') {
		inputPosLon.value = (value / 1e7).toFixed(7);
	} else if (name === 'PosAltCm') {
		inputPosAlt.value = (value / CM_PER_FOOT).toFixed(1);
	} else if (name === 'PosValid') {
		inputPosValid.checked = value !== 0;
	}
};

config._onDisconnected = function() {
	buttonConnect.disabled    = false;
	buttonDisconnect.disabled = true;
	buttonSave.disabled       = true;
	labelTime.innerText       = '';
	labelTimeAcc.innerText    = '';
	inputTimeZone.disabled    = true;
	inputTimeZone.value       = '';
	inputBrightness.disabled  = true;
	inputWifiSsid.disabled    = true;
	inputWifiPass.disabled    = true;
	inputPosLat.disabled      = true;
	inputPosLon.disabled      = true;
	inputPosAlt.disabled      = true;
	inputPosValid.disabled    = true;
};

buttonConnect.onclick = function(event) {
	buttonConnect.disabled = true;
	config.connect()
		.then(() => {
			buttonDisconnect.disabled = false;
			buttonSave.disabled       = false;
			inputTimeZone.disabled    = false;
			inputBrightness.disabled  = false;
			const wifiConfigSupported = config.hasWifiConfig();
			inputWifiSsid.disabled = !wifiConfigSupported;
			inputWifiPass.disabled = !wifiConfigSupported;
			if (!wifiConfigSupported) {
				inputWifiSsid.value = '';
				inputWifiPass.value = '';
			}
			const posConfigSupported = config.hasPositionConfig();
			inputPosLat.disabled = !posConfigSupported;
			inputPosLon.disabled = !posConfigSupported;
			inputPosAlt.disabled = !posConfigSupported;
			inputPosValid.disabled = !posConfigSupported;
			if (!posConfigSupported) {
				inputPosLat.value = '';
				inputPosLon.value = '';
				inputPosAlt.value = '';
				inputPosValid.checked = false;
			}
		})
		.catch((error) => {
			config._log('Error: ' + error);
			buttonConnect.disabled = false;
		});
};

buttonDisconnect.onclick = function(event) {
	config.disconnect();
};

inputTimeZone.oninput = async function(event) {
	const timeZone = parseInt(inputTimeZone.value);

	if (timeZone >= -12 && timeZone <= 12) {
		await config.setValue('TimeZone', timeZone);
	}
}

inputBrightness.oninput = async function(event) {
	const brightness = Math.min(Math.max(inputBrightness.value, 0), 127);
	await config.setValue('Brightness', brightness);
}

inputWifiSsid.onchange = async function(event) {
	await config.setValue('WifiSsid', inputWifiSsid.value);
}

inputWifiPass.onchange = async function(event) {
	await config.setValue('WifiPass', inputWifiPass.value);
}

inputPosLat.onchange = async function(event) {
	const latDeg = parseFloat(inputPosLat.value);
	if (!Number.isNaN(latDeg) && latDeg >= -90 && latDeg <= 90) {
		await config.setValue('PosLatE7', Math.round(latDeg * 1e7));
	}
}

inputPosLon.onchange = async function(event) {
	const lonDeg = parseFloat(inputPosLon.value);
	if (!Number.isNaN(lonDeg) && lonDeg >= -180 && lonDeg <= 180) {
		await config.setValue('PosLonE7', Math.round(lonDeg * 1e7));
	}
}

inputPosAlt.onchange = async function(event) {
	const altFeet = parseFloat(inputPosAlt.value);
	if (!Number.isNaN(altFeet)) {
		await config.setValue('PosAltCm', Math.round(altFeet * CM_PER_FOOT));
	}
}

inputPosValid.onchange = async function(event) {
	await config.setValue('PosValid', inputPosValid.checked ? 1 : 0);
}

buttonSave.onclick = function(event) {
	config.sendCommandSave();
}