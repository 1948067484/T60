'use strict';
'require view';
'require form';
'require uci';
'require ui';
'require t60g-pon.api as api';

function validSn(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	if (!s)
		return true;
	if (/^[A-Za-z0-9]{4}[0-9A-Fa-f]{8}$/.test(s) || /^[0-9A-Fa-f]{16}$/.test(s))
		return true;
	return _('Enter a 12-character SN (e.g. STAR147BB740) or 16-character hex SN.');
}

function validMac(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	if (!s)
		return true;
	var hex = '';
	if (/^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$/.test(s) ||
	    /^([0-9A-Fa-f]{2}-){5}[0-9A-Fa-f]{2}$/.test(s)) {
		hex = s.replace(/[:-]/g, '');
	} else if (/^[0-9A-Fa-f]{12}$/.test(s)) {
		hex = s;
	} else {
		return _('Enter a valid unicast MAC address (e.g. AA:BB:CC:DD:EE:FF).');
	}
	if (/^0{12}$/.test(hex) || (parseInt(hex.slice(0, 2), 16) & 1) !== 0)
		return _('MAC address must be a non-zero unicast address.');
	return true;
}

function validIfname(section_id, value) {
	if (!value)
		return true;
	if (/^[a-zA-Z0-9_.-]{1,15}$/.test(value))
		return true;
	return _('Invalid Linux interface name (1–15 chars: letters, digits, _, ., -).');
}

function validHex6(section_id, value) {
	if (!value)
		return true;
	if (/^[0-9A-Fa-f]{6}$/.test(value))
		return true;
	return _('Enter exactly 6 hexadecimal digits (e.g. 111111).');
}

function validPsk(section_id, value) {
	if (!value)
		return true;
	var s = String(value).trim();
	if (!s)
		return true;
	var lc = s.toLowerCase();
	if (lc === 'sn_sn' || lc === 'auto' || lc === 'zero' || lc === 'zeros')
		return true;
	if (/^[0-9A-Fa-f]{32}$/.test(s))
		return true;
	return _('Enter "sn_sn", "zero", or a 32-character hex key.');
}

function validOmcc(section_id, value) {
	if (!value)
		return true;
	var trimmed = String(value).trim();
	if (!trimmed)
		return true;
	var num = Number(trimmed);
	if (isFinite(num) && Math.floor(num) === num && num >= 0x80 && num <= 0xff)
		return true;
	return _('OMCC version must be between 0x80 and 0xff (e.g. 0xa0 or 0xb4).');
}

function validRegId(section_id, value) {
	if (!value)
		return true;
	if (value.length <= 36 || (/^[0-9A-Fa-f]{2,72}$/.test(value) && value.length % 2 === 0))
		return true;
	return _('Registration ID must be up to 36 ASCII characters or an even-length hex string (max 72 hex chars).');
}

function shortEquipId(model) {
	if (!model)
		return '';
	var parts = String(model).trim().split(/\s+/);
	var last = parts[parts.length - 1] || String(model);
	return last.slice(0, 20);
}

return view.extend({
	statusData: null,
	loadError: null,

	load: function() {
		var self = this;
		api.ensureCss();
		return Promise.all([
			api.execMgrJson('status-json').then(function(st) {
				self.loadError = null;
				return st || {};
			}).catch(function(err) {
				self.loadError = err && err.message ? err.message : String(err);
				return {};
			}),
			uci.load('pon')
		]).then(function(res) {
			if (!uci.get('pon', 'main'))
				uci.add('pon', 'pon', 'main');
			return res[0] || {};
		});
	},

	buildFactoryStrip: function(data) {
		var fac = (data && data.factory) || {};
		var netdevs = (data && data.netdevs) || {};
		var ponName = (netdevs.pon && netdevs.pon.name) || 'pon';

		return E('section', { 'class': 'zpon-card' }, [
			this.loadError ? E('div', { 'class': 'zpon-pill zpon-pill-err', 'style': 'margin-bottom:10px;' },
				_('Error: %s').format(this.loadError)) : '',
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Hardware Identity & Quick Sync')),
					E('div', { 'class': 'zpon-card-sub' }, _('Leave any field blank to use the factory default or auto-detected value below'))
				]),
				E('div', { 'class': 'zpon-actions' }, [
					E('button', {
						'class': 'zpon-btn',
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							api.execMgrJson('sync-factory').then(function(res) {
								api.notify('info', _('Synced empty identity fields from factory MTD (SN: %s).').format((res && res.sn) || '-'));
								window.location.reload();
							}).catch(function(err) {
								btn.disabled = false;
								api.notify('error', _('Factory sync failed: %s').format(err && err.message ? err.message : String(err)));
							});
						}
					}, _('Fill Empty Fields from Factory')),
					E('button', {
						'class': 'zpon-btn zpon-btn-primary',
						'click': function(ev) {
							var btn = ev.currentTarget;
							btn.disabled = true;
							api.execMgr('apply').then(function() {
								api.notify('info', _('Current PON configuration applied to kernel and zte-pond.'));
							}).catch(function(err) {
								api.notify('error', _('Apply failed: %s').format(err && err.message ? err.message : String(err)));
							}).then(function() {
								btn.disabled = false;
							});
						}
					}, _('Apply Now'))
				])
			]),
			E('div', { 'class': 'zpon-hero-stats' }, [
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Factory Model')),
					E('div', { 'class': 'zpon-stat-val' }, fac.model || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Factory SN')),
					E('div', { 'class': 'zpon-stat-val' }, fac.sn || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Hardware Ver')),
					E('div', { 'class': 'zpon-stat-val' }, fac.hw_ver || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Vendor ID')),
					E('div', { 'class': 'zpon-stat-val' }, fac.vendor_id || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Factory MAC')),
					E('div', { 'class': 'zpon-stat-val' }, fac.mac || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Detected PON Netdev')),
					E('div', { 'class': 'zpon-stat-val' }, ponName)
				])
			])
		]);
	},

	render: function(data) {
		this.statusData = data || {};
		var fac = this.statusData.factory || {};
		var netdevs = this.statusData.netdevs || {};
		var ponName = (netdevs.pon && netdevs.pon.name) || 'pon';

		var m = new form.Map('pon', _('PON Custom Parameters'),
			_('Configure optical mode, OLT credentials, ONU identity spoofing, and OMCI/OAM security options. Saving & Applying updates both the kernel driver and zte-pond live.'));

		var s = m.section(form.NamedSection, 'main', 'pon');
		s.anonymous = true;
		s.addremove = false;

		s.tab('general', _('Link & Hardware'));
		s.tab('auth', _('OLT Authentication'));
		s.tab('identity', _('ONU Identity'));
		s.tab('advanced', _('Security & Channel'));

		var o;

		/* Tab 1: Link & Hardware */
		o = s.taboption('general', form.Flag, 'enabled', _('Enable PON Subsystem'),
			_('Turn off to stop zte-pond and power down the optical TX laser.'));
		o.default = '1';
		o.rmempty = false;

		o = s.taboption('general', form.ListValue, 'mode', _('PON Operating Mode'),
			_('Select the optical line protocol matching your ISP OLT.'));
		o.value('xgpon', _('XG-PON (10G Downstream / 2.5G Upstream)'));
		o.value('gpon', _('GPON (2.5G Downstream / 1.25G Upstream)'));
		o.value('xgspon', _('XGS-PON (10G Symmetric)'));
		o.value('epon', _('1G-EPON (1.25G Symmetric)'));
		o.value('10gepon_asym', _('10G-EPON Asymmetric (10G / 1G)'));
		o.value('10gepon_sym', _('10G-EPON Symmetric (10G / 10G)'));
		o.default = 'xgpon';
		o.rmempty = false;

		o = s.taboption('general', form.Value, 'device', _('PON Network Interface'),
			_('Leave blank to auto-detect from Device Tree / sysfs (%s).').format(ponName));
		o.placeholder = ponName;
		o.validate = validIfname;
		o.rmempty = true;

		o = s.taboption('general', form.Flag, 'auto_calibrate', _('Auto-Apply BOSA Calibration'),
			_('Automatically program factory GN28L96/GN28L97 optical lookup tables over I2C on startup.'));
		o.default = '1';
		o.rmempty = false;

		o = s.taboption('general', form.Value, 'i2c_bus', _('Optical I2C Bus Override'),
			_('Optional I2C bus number (e.g. 0 or 1). Leave blank to auto-detect the DT i2c-pon bus.'));
		o.datatype = 'uinteger';
		o.placeholder = _('Auto-detect');
		o.rmempty = true;

		o = s.taboption('general', form.Value, 'ge_ports', _('Reported UNI GE Ports'),
			_('Number of PPTP Ethernet UNI ports advertised to the OLT over OMCI (1–8).'));
		o.datatype = 'range(1,8)';
		o.placeholder = '4';
		o.rmempty = true;

		/* Tab 2: OLT Authentication */
		o = s.taboption('auth', form.Value, 'serial_number', _('PON Serial Number (SN)'),
			_('12-character ASCII+Hex (e.g. STAR147BB740) or 16-digit Hex. Blank uses factory SN.'));
		o.placeholder = fac.sn || 'STAR147BB740';
		o.validate = validSn;
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'macaddr', _('PON MAC Address'),
			_('Custom ONU MAC address for ISP OLT / EPON / IPoE MAC authentication (e.g. AA:BB:CC:DD:EE:FF). Blank uses factory MAC.'));
		o.placeholder = fac.mac || 'AA:BB:CC:DD:EE:FF';
		o.validate = validMac;
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'loid', _('LOID (Logical ONU ID)'),
			_('ISP Logical ONU Identifier for OMCI ME 256 / CTC OAM authentication (max 24 chars).'));
		o.datatype = 'maxlength(24)';
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'loid_password', _('LOID Password'),
			_('Optional LOID password paired with the LOID above (max 12 chars).'));
		o.password = true;
		o.datatype = 'maxlength(12)';
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'registration_id', _('Registration ID / PLOAM Password'),
			_('XG-PON/XGS-PON Registration ID (up to 36 ASCII or 72 hex chars) or GPON 10-byte PLOAM password.'));
		o.password = true;
		o.validate = validRegId;
		o.rmempty = true;

		o = s.taboption('auth', form.Value, 'operator_id', _('Operator ID (OMCI ME 256)'),
			_('4-character operator code reported in OMCI ONU-2G / CTC attributes (e.g. CTC, CMCC, CUCC).'));
		o.datatype = 'maxlength(4)';
		o.placeholder = 'CTC';
		o.rmempty = true;

		/* Tab 3: ONU Identity & Spoofing */
		o = s.taboption('identity', form.Value, 'vendor_id', _('Vendor ID (4 ASCII chars)'),
			_('Reported in OMCI ME 256 Vendor ID. Blank derives from first 4 chars of SN or factory MTD.'));
		o.datatype = 'rangelength(4,4)';
		o.placeholder = fac.vendor_id || 'ZTEG';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'equipment_id', _('Equipment ID / Model'),
			_('Reported in OMCI ME 257 Equipment ID (max 20 chars).'));
		o.datatype = 'maxlength(20)';
		o.placeholder = shortEquipId(fac.model) || 'ZX279133-ONU';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'hardware_version', _('Hardware Version'),
			_('Reported in OMCI ME 256 Version attribute (max 14 chars).'));
		o.datatype = 'maxlength(14)';
		o.placeholder = fac.hw_ver || 'V1.1';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'software_version_a', _('Software Version (Bank A)'),
			_('Active Software Image ME 7 version string (max 14 chars).'));
		o.datatype = 'maxlength(14)';
		o.placeholder = 'V6.0.10P1N1';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'software_version_b', _('Software Version (Bank B)'),
			_('Standby Software Image ME 7 version string (max 14 chars).'));
		o.datatype = 'maxlength(14)';
		o.placeholder = 'V6.0.10P1N1';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'omcc_version', _('OMCC Protocol Version'),
			_('OMCI ME 257 OMCC version (blank = Auto: 0xa0 for GPON, 0xb4 for XG-PON/XGS-PON).'));
		o.value('', _('Auto (Mode Default)'));
		o.value('0x86', '0x86 (ITU-T G.984/G.988 Baseline Only)');
		o.value('0xa0', '0xa0 (ITU-T G.988 Base / GPON)');
		o.value('0xb0', '0xb0 (G.988 Extended)');
		o.value('0xb4', '0xb4 (G.988 XG-PON / XGS-PON)');
		o.value('0xc0', '0xc0 (G.988 Extended v2)');
		o.validate = validOmcc;
		o.rmempty = true;

		o = s.taboption('identity', form.ListValue, 'oam_operator', _('EPON OAM Profile'),
			_('Extended OAM dialect used when operating in EPON / 10G-EPON mode.'));
		o.value('ctc', _('China Telecom (CTC)'));
		o.value('cmcc', _('China Mobile (CMCC)'));
		o.value('cucc', _('China Unicom (CUCC)'));
		o.value('standard', _('IEEE 802.3ah Standard'));
		o.default = 'ctc';
		o.rmempty = true;

		o = s.taboption('identity', form.Value, 'ctc_oui', _('EPON Extended OAM OUI'),
			_('3-byte Organizationally Unique Identifier in hex (e.g. 111111 for CTC).'));
		o.placeholder = '111111';
		o.validate = validHex6;
		o.rmempty = true;

		/* Tab 4: Security & Channel */
		o = s.taboption('advanced', form.Flag, 'disable_enhanced_security', _('Disable Enhanced Security (ME 332)'),
			_('Only enable for legacy OLTs that fail OMCI Enhanced Security Control handshake.'));
		o.default = '0';
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'enh_sec_mode', _('Enhanced Security Handshake Mode'),
			_('Auto negotiates ITU-T G.988 AES-CMAC-128 (16-byte), Huawei MA5800 HMAC-SHA-256, and 17-byte ZTE OLT formats.'));
		o.value('auto', _('Auto (Recommended)'));
		o.value('itu-hmac-sha256', _('ITU-HMAC-SHA256 (Huawei MA5800 Compatible)'));
		o.value('itu', _('Standard ITU-T G.988 (16-byte)'));
		o.value('zte', _('ZTE OLT Compatibility (17-byte)'));
		o.default = 'auto';
		o.rmempty = true;

		o = s.taboption('advanced', form.Value, 'enh_sec_psk', _('Enhanced Security PSK'),
			_('Pre-shared key source: "sn_sn" (default), "zero", or 32-char hex string.'));
		o.password = true;
		o.placeholder = 'sn_sn';
		o.validate = validPsk;
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'omci_tx_mode', _('Kernel OMCI TX Channel'),
			_('Low-level ZX279133 OMCI transmission path. Keep Dual Auto unless debugging OLT quirks.'));
		o.value('5', _('5 — Dual Auto (Recommended)'));
		o.value('0', _('0 — Native Hardware FIFO'));
		o.value('1', _('1 — UGEM DMA Ring'));
		o.value('2', _('2 — Hybrid Mirror'));
		o.default = '5';
		o.rmempty = true;

		o = s.taboption('advanced', form.ListValue, 'omci_ik_mode', _('OMCI Integrity Key (IK) Activation'),
			_('Timing for enabling AES-CMAC OMCI integrity key after PLOAM Key_Report.'));
		o.value('1', _('1 — Activate After Next TX (Recommended)'));
		o.value('0', _('0 — Activate Immediately'));
		o.value('2', _('2 — Delayed Compatibility'));
		o.default = '1';
		o.rmempty = true;

		var self = this;
		return m.render().then(function(mapNode) {
			return E('div', { 'class': 'zpon-root' }, [
				self.buildFactoryStrip(self.statusData),
				E('div', { 'class': 'zpon-card' }, [mapNode])
			]);
		});
	},

	handleSaveApply: function(ev, mode) {
		return this.handleSave(ev).then(function() {
			return uci.changes();
		}).then(function(changes) {
			if (changes && Object.keys(changes).length)
				return uci.apply();
		}).then(function() {
			return ui.changes.init();
		}).then(function() {
			return api.execMgr('apply');
		}).then(function() {
			api.notify('info', _('PON parameters saved and applied live.'));
		}).catch(function(err) {
			api.notify('error', _('Failed to apply PON parameters: %s').format(err && err.message ? err.message : String(err)));
		});
	}
});
