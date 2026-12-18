'use strict';
'require baseclass';
'require fs';
'require ui';

var CSS_ID = 'zpon-stylesheet-v3-r8';
var CSS_HREF = L.resource('t60g-pon/t60g-pon.css') + '?v=3.0.0-8';
var BIND_REQ_PATH = '/tmp/.t60g-pon-bind.req';

function ensureCss() {
	if (typeof document === 'undefined' || document.getElementById(CSS_ID))
		return;
	var link = document.createElement('link');
	link.id = CSS_ID;
	link.rel = 'stylesheet';
	link.href = CSS_HREF;
	document.head.appendChild(link);
}

function parseJsonSafe(raw, fallback) {
	if (typeof raw !== 'string')
		return fallback;
	var text = raw.trim();
	if (!text)
		return fallback;
	try {
		return JSON.parse(text);
	} catch (e) {
		return fallback;
	}
}

function execMgr(cmd) {
	return fs.exec('/usr/sbin/t60g-pon-mgr', [cmd]).then(function(res) {
		var code = (res && typeof res.code === 'number') ? res.code : 0;
		var stdout = (res && typeof res.stdout === 'string') ? res.stdout : '';
		var stderr = (res && typeof res.stderr === 'string') ? res.stderr.trim() : '';

		if (code !== 0) {
			var msg = stderr || stdout.trim() || ('t60g-pon-mgr ' + cmd + ' exited with code ' + code);
			throw new Error(msg);
		}
		return stdout;
	});
}

function execMgrJson(cmd, fallback) {
	var hasFallback = arguments.length >= 2;
	return execMgr(cmd).then(function(out) {
		var parsed = parseJsonSafe(out, null);
		if (parsed === null) {
			if (hasFallback)
				return fallback;
			throw new Error(_('Invalid JSON response from t60g-pon-mgr %s').format(cmd));
		}
		return parsed;
	}).catch(function(err) {
		if (hasFallback)
			return fallback;
		throw err;
	});
}

function serializeBindReq(params) {
	var src = (params && typeof params === 'object') ? params : {};
	var lines = [];
	Object.keys(src).forEach(function(key) {
		if (!/^[a-z0-9_]+$/.test(key))
			return;
		var raw = src[key];
		if (raw === null || raw === undefined)
			return;
		var val;
		if (typeof raw === 'boolean')
			val = raw ? '1' : '0';
		else if (Array.isArray(raw))
			val = raw.join(' ');
		else
			val = String(raw);
		val = val.replace(/[\r\n]+/g, '');
		lines.push(key + '=' + val);
	});
	return lines.join('\n') + '\n';
}

function fetchBindContext(fallback) {
	if (arguments.length >= 1)
		return execMgrJson('bind-context', fallback);
	return execMgrJson('bind-context', {
		ok: false,
		pon_dev: 'pon',
		iptv_installed: false,
		dsa_reserved_vids: [],
		max_l2_bridges: 4,
		br_lan_section: '',
		br_lan_ports: [],
		pulled_ports: [],
		managed_bridges: [],
		lan_pool: [],
		wan: {
			exists: false,
			auto: true,
			device: '',
			proto: '',
			username: '',
			has_password: false,
			wan6_bound: false
		},
		iptv: {
			installed: false,
			enabled: false,
			mode: '',
			wan_dev: '',
			vlan_id: '',
			mcast_vlan: '',
			br_iptv_ports: []
		}
	});
}

function execBindAction(subcmd, params) {
	var payload = serializeBindReq(params);
	return fs.write(BIND_REQ_PATH, payload, 384).then(function() {
		return execMgrJson(subcmd);
	}).catch(function(err) {
		return fs.remove(BIND_REQ_PATH).catch(function() {}).then(function() {
			throw err;
		});
	});
}

function bindWan(params) {
	return execBindAction('bind-wan', params);
}

function bindIptv(params) {
	return execBindAction('bind-iptv', params);
}

function bindBridge(params) {
	return execBindAction('bind-bridge', params);
}

function unbindBridge(params) {
	return execBindAction('unbind-bridge', params);
}

function downloadTmpFile(tmpPath, filename) {
	return fs.read_direct(tmpPath, 'blob').then(function(blob) {
		var url = window.URL.createObjectURL(blob);
		var a = document.createElement('a');
		a.style.display = 'none';
		a.href = url;
		a.download = filename;
		document.body.appendChild(a);
		a.click();
		window.setTimeout(function() {
			document.body.removeChild(a);
			window.URL.revokeObjectURL(url);
		}, 1500);
		return fs.remove(tmpPath).catch(function() {});
	});
}

function notify(type, message) {
	ui.addNotification(null, E('p', {}, message), type || 'info');
}

function flagOn(v) {
	return v === true || v === 1 || v === '1' || v === 'true';
}

function fmtBytes(n) {
	var num = Number(n);
	if (!isFinite(num) || num < 0)
		return '0 B';
	var units = ['B', 'KiB', 'MiB', 'GiB', 'TiB'];
	var idx = 0;
	while (num >= 1024 && idx < units.length - 1) {
		num /= 1024;
		idx++;
	}
	return (idx === 0 ? num.toFixed(0) : num.toFixed(2)) + ' ' + units[idx];
}

function fmtNum(n) {
	var num = Number(n);
	if (!isFinite(num))
		return '-';
	return num.toLocaleString();
}

function modeLabel(mode) {
	var key = mode ? String(mode).toLowerCase() : '';
	var map = {
		xgpon: 'XG-PON (10G / 2.5G)',
		gpon: 'GPON (2.5G / 1.25G)',
		xgspon: 'XGS-PON (10G / 10G)',
		epon: '1G-EPON (1.25G)',
		'10gepon': '10G-EPON Asym (10G / 1G)',
		'10gepon_asym': '10G-EPON Asym (10G / 1G)',
		'10gepon_sym': '10G-EPON Sym (10G / 10G)'
	};
	return map[key] || (mode ? String(mode).toUpperCase() : '-');
}

function stateTone(drv) {
	if (!drv || !drv.present)
		return 'err';
	var s = String(drv.onu_state || '');
	if (flagOn(drv.rx_los))
		return 'err';
	if (/^O5\b/i.test(s) || /EPON_LINK_UP|REGISTERED|OPERATION/i.test(s))
		return flagOn(drv.service_ready) ? 'ok' : 'info';
	if (/^O[2346]\b/i.test(s) || /WAIT_LINK|RANGING|STANDBY|SERIAL|DISCOVERY/i.test(s))
		return 'warn';
	return 'err';
}

function clamp(v, lo, hi) {
	return Math.max(lo, Math.min(hi, v));
}

function ddmSpec(kind) {
	var specs = {
		rx: {
			title: _('RX Optical Power'),
			unit: 'dBm',
			digits: 2,
			min: -35,
			max: -2,
			safeMin: -28,
			safeMax: -8,
			warnMin: -30,
			warnMax: -6
		},
		tx: {
			title: _('TX Optical Power'),
			unit: 'dBm',
			digits: 2,
			min: -4,
			max: 8,
			safeMin: 0.5,
			safeMax: 5.5,
			warnMin: -1,
			warnMax: 6.5
		},
		bias: {
			title: _('TX Bias Current'),
			unit: 'mA',
			digits: 2,
			min: 0,
			max: 90,
			safeMin: 5,
			safeMax: 70,
			warnMin: 2,
			warnMax: 80
		},
		temp: {
			title: _('Module Temperature'),
			unit: '°C',
			digits: 1,
			min: -10,
			max: 90,
			safeMin: 0,
			safeMax: 70,
			warnMin: -5,
			warnMax: 80
		},
		vcc: {
			title: _('Supply Voltage'),
			unit: 'V',
			digits: 3,
			min: 2.9,
			max: 3.7,
			safeMin: 3.13,
			safeMax: 3.47,
			warnMin: 3.05,
			warnMax: 3.55
		}
	};
	return specs[kind];
}

function renderDdmGauge(kind, rawVal) {
	var spec = ddmSpec(kind);
	var num = (rawVal === null || rawVal === undefined || rawVal === '') ? NaN : Number(rawVal);
	var hasVal = isFinite(num);
	var span = spec.max - spec.min;
	var safeLeft = ((spec.safeMin - spec.min) / span) * 100;
	var safeWidth = ((spec.safeMax - spec.safeMin) / span) * 100;
	var pct = hasVal ? clamp(((num - spec.min) / span) * 100, 0, 100) : 0;

	var tone = 'muted';
	var badge = _('N/A');
	if (hasVal) {
		if (num >= spec.safeMin && num <= spec.safeMax) {
			tone = 'ok';
			badge = _('Optimal');
		} else if (num >= spec.warnMin && num <= spec.warnMax) {
			tone = 'warn';
			badge = _('Marginal');
		} else {
			tone = 'err';
			badge = (kind === 'rx' && num <= -35) ? _('No Signal') : _('Alert');
		}
	}

	return E('div', { 'class': 'zpon-gauge' }, [
		E('div', { 'class': 'zpon-gauge-head' }, [
			E('span', { 'class': 'zpon-gauge-name' }, spec.title),
			E('span', { 'class': 'zpon-pill zpon-pill-' + tone }, badge)
		]),
		E('div', { 'class': 'zpon-gauge-value' }, [
			hasVal ? num.toFixed(spec.digits) : '--',
			E('span', { 'class': 'zpon-gauge-unit' }, spec.unit)
		]),
		E('div', { 'class': 'zpon-gauge-track' }, [
			E('div', {
				'class': 'zpon-gauge-safe',
				'style': 'left:' + safeLeft.toFixed(1) + '%;width:' + safeWidth.toFixed(1) + '%;'
			}),
			hasVal ? E('div', {
				'class': 'zpon-gauge-fill is-' + tone,
				'style': 'width:' + pct.toFixed(1) + '%;'
			}) : '',
			hasVal ? E('div', {
				'class': 'zpon-gauge-marker is-' + tone,
				'style': 'left:' + pct.toFixed(1) + '%;'
			}) : ''
		]),
		E('div', { 'class': 'zpon-gauge-range' }, [
			E('span', {}, String(spec.min) + ' ' + spec.unit),
			E('span', {}, _('Safe: %s..%s').format(spec.safeMin, spec.safeMax)),
			E('span', {}, String(spec.max) + ' ' + spec.unit)
		])
	]);
}

function pill(tone, text) {
	return E('span', { 'class': 'zpon-pill zpon-pill-' + tone }, text);
}

return baseclass.extend({
	ensureCss: ensureCss,
	parseJsonSafe: parseJsonSafe,
	execMgr: execMgr,
	execMgrJson: execMgrJson,
	fetchBindContext: fetchBindContext,
	execBindAction: execBindAction,
	bindWan: bindWan,
	bindIptv: bindIptv,
	bindBridge: bindBridge,
	unbindBridge: unbindBridge,
	downloadTmpFile: downloadTmpFile,
	notify: notify,
	flagOn: flagOn,
	fmtBytes: fmtBytes,
	fmtNum: fmtNum,
	modeLabel: modeLabel,
	stateTone: stateTone,
	renderDdmGauge: renderDdmGauge,
	pill: pill
});
