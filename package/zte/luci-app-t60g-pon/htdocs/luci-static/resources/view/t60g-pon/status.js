'use strict';
'require view';
'require dom';
'require poll';
'require rpc';
'require uci';
'require ui';
'require t60g-pon.api as api';

var callNetIfaces = rpc.declare({
	object: 'network.interface',
	method: 'dump',
	expect: { 'interface': [] }
});

function renderKvRow(label, value) {
	return E('div', { 'class': 'zpon-kv-row' }, [
		E('span', { 'class': 'zpon-kv-k' }, label),
		E('span', { 'class': 'zpon-kv-v' }, (value !== null && value !== undefined && value !== '') ? String(value) : '-')
	]);
}

function renderSignalCell(label, ok, okText, badText, warnWhenBad) {
	var tone = ok ? 'ok' : (warnWhenBad ? 'warn' : 'err');
	return E('div', { 'class': 'zpon-signal-cell' }, [
		E('span', {}, label),
		api.pill(tone, ok ? okText : badText)
	]);
}

function formatAuthStatus(drv, pond) {
	var code = (pond && pond.authentication_status !== null && pond.authentication_status !== undefined)
		? Number(pond.authentication_status)
		: (drv && drv.loid_auth_status !== '' && drv.loid_auth_status !== undefined ? Number(drv.loid_auth_status) : NaN);

	var map = {
		0: _('Initial'),
		1: _('Success'),
		2: _('LOID Not Found'),
		3: _('Password Mismatch'),
		4: _('Duplicate LOID')
	};
	if (isFinite(code) && map[code])
		return map[code];
	if (pond && pond.authentication_meaning && pond.authentication_meaning !== 'unreported')
		return pond.authentication_meaning;
	return _('Unreported');
}

function formatEnhSecurity(pond) {
	if (!pond)
		return '-';
	if (!pond.enhanced_security)
		return _('Disabled');
	var st = Number(pond.enhanced_security_state || 0);
	var mode = pond.enhanced_security_mode ? String(pond.enhanced_security_mode).toUpperCase() : 'AUTO';
	var msk = pond.msk_active ? ' · MSK' : '';
	return _('State %s').format(st) + ' (' + mode + msk + ')';
}

function formatPbitMask(mask) {
	var m = Number(mask);
	if (!isFinite(m) || m <= 0)
		return '-';
	if ((m & 0xff) === 0xff)
		return _('Any');
	var bits = [];
	for (var i = 0; i < 8; i++) {
		if (m & (1 << i))
			bits.push(i);
	}
	return 'P' + bits.join(',');
}

function formatVid(v) {
	var n = Number(v);
	if (!isFinite(n) || n === 0 || n === 4096 || n === 65535)
		return _('Any');
	if (n === 65534)
		return 'Untagged';
	return String(n);
}

function pillWithTitle(tone, text, title) {
	var attrs = { 'class': 'zpon-pill zpon-pill-' + tone };
	if (title)
		attrs.title = title;
	return E('span', attrs, text);
}

function isValidVidNum(v) {
	var n = Number(v);
	return isFinite(n) && Math.floor(n) === n && n >= 1 && n <= 4094;
}

function resolveFlowSpec(flow, baseDev) {
	var base = baseDev || 'pon';
	var act = String((flow && flow.vlan_act_str) || 'PASS').toUpperCase();
	var rawUni = (flow && flow.uni_vid !== undefined) ? Number(flow.uni_vid) : Number(flow && flow.vlan_id);
	var rawAni = (flow && flow.ani_vid !== undefined) ? Number(flow.ani_vid) : Number(flow && flow.vlan_id);
	var uniOk = isValidVidNum(rawUni);
	var aniOk = isValidVidNum(rawAni);

	if (act === 'PUSH_ANI' && aniOk) {
		return {
			vid: rawAni,
			dev: base + '.' + rawAni,
			barePon: false,
			isTranslate: false,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: _('PUSH_ANI → ANI VID %d').format(rawAni),
			hint: _('UNI is Untagged and ANI is %d (PUSH_ANI): binds %s.%d directly on the 420 driver fastpath.').format(rawAni, base, rawAni)
		};
	}

	if (aniOk && uniOk && rawUni !== rawAni) {
		return {
			vid: rawAni,
			dev: base + '.' + rawAni,
			barePon: false,
			isTranslate: true,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: _('TRANSLATE (UNI %d ↔ ANI %d)').format(rawUni, rawAni),
			hint: _('OLT VLAN translation detected (UNI %d ↔ ANI %d): defaults to ANI VID %s.%d for zero-rewrite hardware offload.').format(rawUni, rawAni, base, rawAni)
		};
	}

	if (aniOk) {
		return {
			vid: rawAni,
			dev: base + '.' + rawAni,
			barePon: false,
			isTranslate: false,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: 'PASS → ' + base + '.' + rawAni,
			hint: _('Standard 802.1Q subinterface %s.%d with automatic NPU hardware offload.').format(base, rawAni)
		};
	}

	if (uniOk) {
		return {
			vid: rawUni,
			dev: base + '.' + rawUni,
			barePon: false,
			isTranslate: false,
			uniVid: rawUni,
			aniVid: rawAni,
			ruleTag: 'UNI → ' + base + '.' + rawUni,
			hint: _('Binds 802.1Q subinterface %s.%d based on UNI VID.').format(base, rawUni)
		};
	}

	return {
		vid: null,
		dev: base,
		barePon: true,
		isTranslate: false,
		uniVid: rawUni,
		aniVid: rawAni,
		ruleTag: _('Untagged → %s').format(base),
		hint: _('Both UNI and ANI are Untagged: WAN binds directly to the bare %s netdev without an 802.1Q tag.').format(base)
	};
}

function isDsaReserved(vid, ctx) {
	if (vid === null || vid === undefined || !ctx || !Array.isArray(ctx.dsa_reserved_vids))
		return false;
	return ctx.dsa_reserved_vids.indexOf(Number(vid)) !== -1;
}

function findManagedBridgesForVid(vid, isMc, ctx) {
	if (vid === null || vid === undefined || !ctx || !Array.isArray(ctx.managed_bridges))
		return [];
	var num = Number(vid);
	return ctx.managed_bridges.filter(function(b) {
		if (Number(b.vid) === num)
			return true;
		if (isMc && Number(b.mcast_vid) === num)
			return true;
		return false;
	});
}

return view.extend({
	statusData: null,
	wanIfaces: null,
	bindContext: null,
	loadError: null,
	autoPoll: true,
	busy: false,
	rootEl: null,

	fetchAll: function() {
		var self = this;
		return Promise.all([
			api.execMgrJson('status-json').then(function(st) {
				self.loadError = null;
				return st || {};
			}).catch(function(err) {
				self.loadError = err && err.message ? err.message : String(err);
				return self.statusData || {};
			}),
			L.resolveDefault(callNetIfaces(), []),
			api.fetchBindContext().catch(function() {
				return self.bindContext || {};
			})
		]);
	},

	load: function() {
		api.ensureCss();
		return Promise.all([
			this.fetchAll(),
			uci.load('pon').catch(function() { return null; })
		]);
	},

	runAction: function(cmd, label, confirmText) {
		var self = this;
		var execute = function() {
			self.busy = true;
			return api.execMgr(cmd).then(function() {
				api.notify('info', _('%s completed successfully.').format(label));
				return self.refreshView();
			}).catch(function(err) {
				api.notify('error', _('%s failed: %s').format(label, err && err.message ? err.message : String(err)));
			}).then(function() {
				self.busy = false;
			});
		};

		if (!confirmText)
			return execute();

		ui.showModal(_('Confirm Action'), [
			E('p', {}, confirmText),
			E('div', { 'class': 'right' }, [
				E('button', {
					'class': 'zpon-btn',
					'click': ui.hideModal
				}, _('Cancel')),
				' ',
				E('button', {
					'class': 'zpon-btn zpon-btn-danger',
					'style': 'margin-left:8px;',
					'click': function() {
						ui.hideModal();
						execute();
					}
				}, label)
			])
		]);
	},

	refreshView: function() {
		var self = this;
		if (!this.rootEl || this.busy)
			return Promise.resolve();
		return this.fetchAll().then(function(pair) {
			self.statusData = pair[0] || {};
			self.wanIfaces = Array.isArray(pair[1]) ? pair[1] : [];
			self.bindContext = pair[2] || self.bindContext || {};
			if (self.rootEl)
				dom.content(self.rootEl, self.buildDashboard());
		});
	},

	buildHeroCard: function(st) {
		var self = this;
		var drv = st.driver || {};
		var fac = st.factory || {};
		var pond = st.pond || null;

		var tone = api.stateTone(drv);
		var headline = drv.present
			? (drv.onu_state || _('Stopped'))
			: _('Driver Unavailable');
		var modeText = api.modeLabel(drv.mode || uci.get('pon', 'main', 'mode') || 'xgpon');
		var srvReady = api.flagOn(drv.service_ready) || (pond && pond.backend_state === 'ready');
		var rxLos = api.flagOn(drv.rx_los);
		var txOn = api.flagOn(drv.tx_enabled);

		var oltParts = pond
			? [pond.olt_vendor_id, pond.olt_equipment_id, pond.olt_version].filter(function(x) { return !!x; })
			: [];
		var oltLabel = oltParts.length ? oltParts.join(' / ') : '-';

		var allocGem = (pond && (pond.active_alloc_id !== null || pond.active_gem_id !== null))
			? ((pond.active_alloc_id !== null ? pond.active_alloc_id : '-') + ' / ' +
			   (pond.active_gem_id !== null ? pond.active_gem_id : '-'))
			: '-';

		var loidLabel = (drv.loid ? (drv.loid + ' · ') : '') + formatAuthStatus(drv, pond);
		var ctrlPlane = pond
			? ((pond.protocol || 'omci').toUpperCase() + ' · ' + (pond.backend_state || 'idle'))
			: _('Stopped');

		var modelBadge = (fac.model || '') + (fac.hw_ver ? ' (' + fac.hw_ver + ')' : '');

		return E('section', { 'class': 'zpon-hero' }, [
			this.loadError ? E('div', { 'class': 'zpon-pill zpon-pill-err' }, this.loadError) : '',
			E('div', { 'class': 'zpon-hero-top' }, [
				E('div', { 'class': 'zpon-hero-state' }, [
					E('span', { 'class': 'zpon-beacon is-' + tone }),
					E('div', {}, [
						E('div', { 'class': 'zpon-hero-headline' }, headline),
						E('div', { 'class': 'zpon-hero-meta' }, [
							api.pill('info', modeText),
							api.pill(srvReady ? 'ok' : 'warn', srvReady ? _('Datapath Ready') : _('Provisioning')),
							api.pill(rxLos ? 'err' : 'ok', rxLos ? _('Optical LOS') : _('Signal Present')),
							api.pill(txOn ? 'ok' : 'muted', txOn ? _('TX Laser ON') : _('TX Laser OFF')),
							modelBadge ? api.pill('muted', modelBadge) : '',
							(drv.sn || fac.sn) ? E('span', { 'class': 'zpon-mono' }, 'SN: ' + (drv.sn || fac.sn)) : ''
						])
					])
				]),
				E('div', { 'class': 'zpon-actions' }, [
					E('button', {
						'class': 'zpon-btn zpon-btn-primary',
						'click': function() { self.runAction('apply', _('Apply Settings')); }
					}, _('Apply')),
					E('button', {
						'class': 'zpon-btn',
						'click': function() { self.runAction('register', _('Re-register ONU')); }
					}, _('Re-register')),
					E('button', {
						'class': 'zpon-btn',
						'click': function() { self.runAction('calibrate', _('BOSA Calibration')); }
					}, _('Calibrate BOSA')),
					E('button', {
						'class': 'zpon-btn',
						'click': function() {
							self.runAction('reinit', _('Re-init PON'),
								_('Re-initializing the PON MAC & SerDes will temporarily drop the optical link and PPPoE sessions. Continue?'));
						}
					}, _('Re-init')),
					E('button', {
						'class': 'zpon-btn zpon-btn-danger',
						'click': function() {
							self.runAction('stop', _('Stop Laser'),
								_('This will shut down the PON daemon and disable the TX optical laser until re-applied. Continue?'));
						}
					}, _('Stop Laser')),
					E('button', {
						'class': 'zpon-btn',
						'click': function(ev) {
							self.autoPoll = !self.autoPoll;
							ev.currentTarget.textContent = self.autoPoll ? _('Auto: 5s') : _('Auto: Paused');
						}
					}, this.autoPoll ? _('Auto: 5s') : _('Auto: Paused')),
					E('button', {
						'class': 'zpon-btn',
						'click': function() { self.refreshView(); }
					}, _('Refresh'))
				])
			]),
			E('div', { 'class': 'zpon-hero-stats' }, [
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('OLT Vendor / Ver')),
					E('div', { 'class': 'zpon-stat-val' }, oltLabel)
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('ONU-ID')),
					E('div', { 'class': 'zpon-stat-val' }, drv.onu_id || '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('EqD')),
					E('div', { 'class': 'zpon-stat-val' }, drv.eqd !== undefined ? String(drv.eqd) : '-')
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Alloc / GEM')),
					E('div', { 'class': 'zpon-stat-val' }, allocGem)
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('LOID / Auth')),
					E('div', { 'class': 'zpon-stat-val' }, loidLabel)
				]),
				E('div', { 'class': 'zpon-stat-tile' }, [
					E('div', { 'class': 'zpon-stat-label' }, _('Control Plane')),
					E('div', { 'class': 'zpon-stat-val' }, ctrlPlane)
				])
			])
		]);
	},

	buildOpticalCard: function(st) {
		var opt = st.optical || {};
		var calibStatus = opt.calib_busy ? 'busy' : (opt.calib_status || _('unknown'));
		var calibTone = (opt.calib_status === 'applied' || opt.calib_status === 'already_calibrated')
			? 'ok'
			: (opt.calib_status === 'partition_present' || opt.calib_busy ? 'warn' : 'err');

		return E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Optical Transceiver Telemetry (SFF-8472 DDM)')),
					E('div', { 'class': 'zpon-card-sub' }, _('Real-time BOSA optical power, bias, temperature, and calibration status'))
				]),
				api.pill(calibTone, _('Calibration: %s').format(calibStatus))
			]),
			E('div', { 'class': 'zpon-ddm-grid' }, [
				api.renderDdmGauge('rx', opt.rx_power_dbm),
				api.renderDdmGauge('tx', opt.tx_power_dbm),
				api.renderDdmGauge('bias', opt.tx_bias_ma),
				api.renderDdmGauge('temp', opt.temp_c),
				api.renderDdmGauge('vcc', opt.vcc_v)
			]),
			E('div', { 'class': 'zpon-bosa-strip' }, [
				E('span', {}, [_('Chip: '), E('strong', {}, opt.chip || 'GN28L97')]),
				E('span', {}, [_('I2C Bus: '), E('strong', {}, opt.i2c_bus !== undefined ? String(opt.i2c_bus) : '-')]),
				E('span', {}, [_('Partition: '), E('strong', {}, opt.calib_partition || '-')]),
				E('span', {}, [_('Calib Bytes: '), E('strong', {}, opt.calib_bytes !== undefined ? String(opt.calib_bytes) : '-')]),
				E('span', {}, [_('A2 Status: '), E('strong', {}, (opt.a2_status || '-') + (opt.a2_page ? ' (' + opt.a2_page + ')' : ''))]),
				E('span', {}, [_('APD LUT: '), E('strong', {}, opt.apd_lut_head || '-')])
			])
		]);
	},

	buildTelemetryGrid: function(st) {
		var drv = st.driver || {};
		var pond = st.pond || null;

		var rxLos = api.flagOn(drv.rx_los);
		var opsd = api.flagOn(drv.bosa_opsd);
		var txOn = api.flagOn(drv.tx_enabled);
		var pll = api.flagOn(drv.pll_locked);
		var cdr = api.flagOn(drv.cdr_locked);
		var dsSync = api.flagOn(drv.ds_synced);
		var micOk = api.flagOn(drv.omci_mic_verified);
		var keysOk = api.flagOn(drv.keys_derived);

		var omccHex = (pond && isFinite(Number(pond.omcc_version)))
			? ('0x' + Number(pond.omcc_version).toString(16))
			: '-';

		var physCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('h3', { 'class': 'zpon-card-title' }, _('Physical Layer & Security'))
			]),
			E('div', { 'class': 'zpon-signal-grid' }, [
				renderSignalCell('LOS', !rxLos, _('OK'), _('ALARM'), false),
				renderSignalCell('OPSD', opsd, _('ON'), _('OFF'), true),
				renderSignalCell('TX', txOn, _('ON'), _('OFF'), true),
				renderSignalCell('PLL', pll, _('LOCKED'), _('UNLOCKED'), false),
				renderSignalCell('CDR', cdr, _('LOCKED'), _('UNLOCKED'), true),
				renderSignalCell('SYNC', dsSync, _('LOCKED'), _('UNLOCKED'), true),
				renderSignalCell('KEYS', keysOk, _('OK'), _('PENDING'), true),
				renderSignalCell('MIC', micOk, _('VERIFIED'), _('PENDING'), true)
			]),
			E('div', { 'class': 'zpon-kv' }, [
				renderKvRow(_('SerDes Sequence'), drv.serdes_sequence),
				renderKvRow(_('Init Stage'), drv.init_stage),
				renderKvRow(_('PON Tag'), drv.pon_tag),
				renderKvRow(_('Enhanced Security'), formatEnhSecurity(pond)),
				renderKvRow(_('OMCI TX / IK Mode'),
					(drv.omci_tx_mode !== undefined ? drv.omci_tx_mode : '-') + ' / ' +
					(drv.omci_ik_mode !== undefined ? drv.omci_ik_mode : '-')),
				renderKvRow(_('OMCC Version'), omccHex)
			])
		]);

		var tcontGemVlan = pond
			? [pond.tcont_count || 0, pond.gem_port_count || 0, pond.vlan_rule_count || 0].join(' / ')
			: '-';

		var protoCard = E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('h3', { 'class': 'zpon-card-title' }, _('Protocol & Reliability Counters'))
			]),
			E('div', { 'class': 'zpon-kv' }, [
				renderKvRow(_('PLOAM RX / TX'), api.fmtNum(drv.ploam_rx_cnt) + ' / ' + api.fmtNum(drv.ploam_tx_cnt)),
				renderKvRow(_('Last PLOAM ID'), drv.last_ploam_id),
				renderKvRow(_('OMCI RX / TX'), api.fmtNum(drv.omci_rx_cnt) + ' / ' + api.fmtNum(drv.omci_tx_cnt)),
				renderKvRow(_('UGEM OMCC TX'), api.fmtNum(drv.ugem_omcc_tx_pkts)),
				renderKvRow(_('Hardware IRQs'), api.fmtNum(drv.irq_cnt)),
				renderKvRow(_('Key Ctrl / Reports'), api.fmtNum(drv.key_ctrl_rx) + ' / ' + api.fmtNum(drv.key_report_tx)),
				renderKvRow(_('Deactivate / Disable-SN'), api.fmtNum(drv.deactivate_cnt) + ' / ' + api.fmtNum(drv.disable_sn_cnt)),
				renderKvRow(_('FIFO / O5 Recoveries'), api.fmtNum(drv.fifo_recoveries) + ' / ' + api.fmtNum(drv.o5_stall_recoveries)),
				renderKvRow(_('T-CONT / GEM / VLAN Rules'), tcontGemVlan),
				renderKvRow(_('OMCI Parse Errors'), pond ? api.fmtNum(pond.parse_errors) : '0')
			])
		]);

		return E('div', { 'class': 'zpon-grid-2' }, [physCard, protoCard]);
	},

	buildNetdevsCard: function(st) {
		var nets = st.netdevs || {};
		var baseName = (nets.pon && nets.pon.name) || uci.get('pon', 'main', 'device') || 'pon';
		var rows = [];

		if (nets.pon && nets.pon.present)
			rows.push({ role: _('PON Base'), data: nets.pon });
		if (Array.isArray(nets.vlans)) {
			nets.vlans.forEach(function(v) {
				rows.push({ role: _('VLAN Subif'), data: v });
			});
		}

		var ctx = this.bindContext || {};
		var roleMap = {};
		function pushRole(dev, desc) {
			if (!dev || !desc)
				return;
			if (!roleMap[dev])
				roleMap[dev] = [];
			if (roleMap[dev].indexOf(desc) === -1)
				roleMap[dev].push(desc);
		}

		(this.wanIfaces || []).forEach(function(ifc) {
			if (!ifc || !ifc.interface)
				return;
			pushRole(String(ifc.device || ''), ifc.interface);
			pushRole(String(ifc.l3_device || ''), ifc.interface);
		});
		if (ctx.wan && ctx.wan.exists && ctx.wan.auto && ctx.wan.device) {
			pushRole(ctx.wan.device, 'wan' + (ctx.wan.wan6_bound ? '+wan6' : ''));
		}
		if (ctx.iptv && ctx.iptv.vlan_id)
			pushRole(baseName + '.' + ctx.iptv.vlan_id, 'zte_iptv.vlan_id');
		if (ctx.iptv && ctx.iptv.mcast_vlan)
			pushRole(baseName + '.' + ctx.iptv.mcast_vlan, 'zte_iptv.mcast_vlan');
		(ctx.managed_bridges || []).forEach(function(b) {
			if (b.pon_dev)
				pushRole(b.pon_dev, b.bridge);
			if (b.mcast_dev)
				pushRole(b.mcast_dev, b.bridge + ' (mcast)');
		});

		var tableNode = rows.length ? E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, _('Interface')),
						E('th', {}, _('Role')),
						E('th', {}, _('Link State')),
						E('th', {}, _('Carrier')),
						E('th', {}, _('RX Packets / Bytes')),
						E('th', {}, _('TX Packets / Bytes'))
					])
				]),
				E('tbody', {}, rows.map(function(item) {
					var nd = item.data;
					var up = nd.operstate === 'up' || nd.carrier === 1;
					var extraRoles = roleMap[nd.name] || [];
					var roleLabel = item.role + (extraRoles.length ? ' (' + extraRoles.join(' · ') + ')' : '');
					return E('tr', {}, [
						E('td', { 'class': 'zpon-mono' }, E('strong', {}, nd.name)),
						E('td', {}, roleLabel),
						E('td', {}, api.pill(up ? 'ok' : 'muted', String(nd.operstate || 'down').toUpperCase())),
						E('td', {}, api.pill(nd.carrier === 1 ? 'ok' : 'warn', nd.carrier === 1 ? _('UP') : _('NO CARRIER'))),
						E('td', { 'class': 'zpon-mono' }, api.fmtNum(nd.rx_packets) + ' / ' + api.fmtBytes(nd.rx_bytes)),
						E('td', { 'class': 'zpon-mono' }, api.fmtNum(nd.tx_packets) + ' / ' + api.fmtBytes(nd.tx_bytes))
					]);
				}))
			])
		]) : E('div', { 'class': 'zpon-empty' }, _('No active PON network interfaces detected.'));

		return E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('PON Network Interfaces & VLAN Offload')),
					E('div', { 'class': 'zpon-card-sub' }, _('Hardware NPU WAN offload automatically attaches to any %s.<VID> interface').format(baseName))
				])
			]),
			tableNode,
			E('div', { 'class': 'zpon-hint' },
				_('Tip: In Network → Interfaces, you can bind WAN (PPPoE/DHCP) to %s.<VLAN_ID> with any VLAN ID (1–4094), or swap WAN/LAN freely across Ethernet and PON ports with hardware flow offloading enabled.').format(baseName))
		]);
	},

	getPonBaseDev: function(st) {
		var ctx = this.bindContext || {};
		var nets = (st && st.netdevs) || {};
		return ctx.pon_dev || (nets.pon && nets.pon.name) || uci.get('pon', 'main', 'device') || 'pon';
	},

	getFlowOccupancies: function(flow, spec, st) {
		var ctx = this.bindContext || {};
		var isMc = api.flagOn(flow.multicast);
		var badges = [];
		var wan = ctx.wan || {};
		var iptv = ctx.iptv || {};

		if (!isMc && wan.exists && wan.auto && wan.device === spec.dev) {
			var protoText = String(wan.proto || 'dhcp').toUpperCase();
			badges.push({
				tone: 'ok',
				text: _('Bound WAN (%s)').format(protoText + (wan.wan6_bound ? '+wan6' : ''))
			});
		}

		if (spec.vid !== null) {
			if (!isMc && String(iptv.vlan_id || '') === String(spec.vid)) {
				badges.push({
					tone: 'accent',
					text: _('IPTV Service VLAN')
				});
			}
			if (String(iptv.mcast_vlan || '') === String(spec.vid)) {
				badges.push({
					tone: 'purple',
					text: _('IPTV Multicast VLAN')
				});
			}

			var mbrs = findManagedBridgesForVid(spec.vid, isMc, ctx);
			var seenBridges = {};
			mbrs.forEach(function(b) {
				seenBridges[b.bridge] = true;
				var modeShort = b.mode === 'tagged' ? 'Trunk' : _('Untagged');
				var portText = Array.isArray(b.lan_ports) && b.lan_ports.length ? b.lan_ports.join(',') : b.bridge;
				badges.push({
					tone: 'warn',
					text: _('D-13 Bridge (%s %s)').format(portText, modeShort)
				});
			});

			var l2Slots = (st && st.l2br && Array.isArray(st.l2br.slots)) ? st.l2br.slots : [];
			l2Slots.forEach(function(s) {
				if (seenBridges[s.bridge])
					return;
				if (s.pon_ifname === spec.dev || (isMc && s.mcast_ifname === spec.dev)) {
					seenBridges[s.bridge] = true;
					badges.push({
						tone: 'warn',
						text: _('D-13 Bridge (%s)').format(s.bridge || '-')
					});
				}
			});
		}

		return badges;
	},

	buildFlowsCard: function(st) {
		var self = this;
		var dp = st.datapath || {};
		var pond = st.pond || null;
		var ctx = this.bindContext || {};
		var baseDev = this.getPonBaseDev(st);
		var iptvInstalled = !!ctx.iptv_installed;
		var flows = Array.isArray(dp.candidates) ? dp.candidates : [];

		var derivedVids = [];
		flows.forEach(function(f) {
			var sp = resolveFlowSpec(f, baseDev);
			if (sp.vid !== null && derivedVids.indexOf(sp.vid) === -1)
				derivedVids.push(sp.vid);
		});
		var oltVlans = (pond && Array.isArray(pond.vlan_ids) && pond.vlan_ids.length)
			? pond.vlan_ids.join(', ')
			: (derivedVids.length ? derivedVids.join(', ') : '');

		var bodyNode = flows.length ? E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, _('Type')),
						E('th', {}, _('Alloc-ID')),
						E('th', {}, _('GEM-ID')),
						E('th', {}, _('UNI VID')),
						E('th', {}, _('ANI VID')),
						E('th', {}, _('Action')),
						E('th', {}, _('P-Bit Mask')),
						E('th', {}, _('Encryption')),
						E('th', {}, _('Current Binding')),
						E('th', {}, _('Quick Bind / Actions'))
					])
				]),
				E('tbody', {}, flows.map(function(f) {
					var isMc = api.flagOn(f.multicast);
					var actStr = f.vlan_act_str ? String(f.vlan_act_str).toUpperCase() : 'PASS';
					var spec = resolveFlowSpec(f, baseDev);
					var dsaBlocked = isDsaReserved(spec.vid, ctx);
					var occ = self.getFlowOccupancies(f, spec, st);

					var actCell;
					if (actStr === 'TRANSLATE')
						actCell = pillWithTitle('warn', 'TRANSLATE', spec.hint);
					else if (actStr === 'PUSH_ANI')
						actCell = pillWithTitle('info', 'PUSH_ANI', spec.hint);
					else
						actCell = E('span', { 'class': 'zpon-mono' }, actStr);

					var occNode = occ.length
						? E('div', { 'class': 'zpon-occ-badges' }, occ.map(function(o) { return api.pill(o.tone, o.text); }))
						: E('span', { 'style': 'color:var(--zpon-text-muted);font-size:11.5px;' }, _('Unbound'));

					var btns = [];
					if (!isMc) {
						var wanBound = !!(ctx.wan && ctx.wan.exists && ctx.wan.auto && ctx.wan.device === spec.dev);
						btns.push(E('button', {
							'class': 'zpon-btn zpon-btn-xs ' + (wanBound ? 'zpon-btn-soft-ok' : 'zpon-btn-primary'),
							'disabled': dsaBlocked ? 'disabled' : null,
							'title': dsaBlocked
								? _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
								: spec.hint,
							'click': function() { self.openWanBindModal(f, spec, flows); }
						}, wanBound ? _('Modify WAN') : _('Bind WAN')));

						if (!iptvInstalled) {
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': _('Package luci-app-zte-iptv is not installed.')
							}, _('Bind IPTV')));
						} else if (spec.barePon || dsaBlocked) {
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': spec.barePon
									? _('IPTV binding requires a tagged 802.1Q VLAN ID (1–4094); untagged bare PON cannot be used as an IPTV VLAN.')
									: _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
							}, _('Bind IPTV')));
						} else {
							var isIptvUc = !!(ctx.iptv && String(ctx.iptv.vlan_id || '') === String(spec.vid));
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs ' + (isIptvUc ? 'zpon-btn-soft-blue' : ''),
								'click': function() { self.openIptvBindModal(f, spec, 'unicast', flows); }
							}, isIptvUc ? _('IPTV Service ✓') : _('Bind IPTV')));
						}

						if (spec.barePon || dsaBlocked) {
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': spec.barePon
									? _('D-13 optical L2 bridge requires a numerical VLAN ID (1–4094) to build %s.<VID>.').format(baseDev)
									: _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
							}, _('Bridge to LAN')));
						} else {
							var inBr = findManagedBridgesForVid(spec.vid, false, ctx).length > 0;
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs ' + (inBr ? 'zpon-btn-soft-ok' : ''),
								'click': function() { self.openBridgeBindModal(f, spec, flows); }
							}, inBr ? _('Configure Bridge') : _('Bridge to LAN')));
						}
					} else {
						if (!iptvInstalled) {
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': _('Package luci-app-zte-iptv is not installed.')
							}, _('Bind IPTV Multicast')));
						} else if (spec.vid === null || dsaBlocked) {
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs',
								'disabled': 'disabled',
								'title': spec.vid === null
									? _('Multicast flow has no valid numerical ANI/UNI VLAN ID (1–4094).')
									: _('VLAN %d conflicts with reserved internal switch S-VLANs (%s).').format(spec.vid, (ctx.dsa_reserved_vids || []).join(', '))
							}, _('Bind IPTV Multicast')));
						} else {
							var isIptvMc = !!(ctx.iptv && String(ctx.iptv.mcast_vlan || '') === String(spec.vid));
							btns.push(E('button', {
								'class': 'zpon-btn zpon-btn-xs zpon-btn-soft-purple',
								'click': function() { self.openIptvBindModal(f, spec, 'multicast', flows); }
							}, isIptvMc ? _('Multicast VLAN %d ✓').format(spec.vid) : _('Bind IPTV Multicast')));
						}
					}

					return E('tr', {}, [
						E('td', {}, api.pill(isMc ? 'info' : 'ok', isMc ? _('Multicast') : _('Unicast'))),
						E('td', { 'class': 'zpon-mono' }, isMc ? '-' : String(f.alloc_id)),
						E('td', { 'class': 'zpon-mono' }, String(f.gem_id) + ' (0x' + Number(f.gem_id || 0).toString(16) + ')'),
						E('td', { 'class': 'zpon-mono' }, formatVid(f.uni_vid !== undefined ? f.uni_vid : f.vlan_id)),
						E('td', { 'class': 'zpon-mono' }, E('strong', {}, formatVid(f.ani_vid !== undefined ? f.ani_vid : f.vlan_id))),
						E('td', {}, actCell),
						E('td', { 'class': 'zpon-mono' }, formatPbitMask(f.pbit_mask)),
						E('td', {}, api.pill(api.flagOn(f.aes_enable) ? 'ok' : 'muted', api.flagOn(f.aes_enable) ? _('AES-128') : _('Plain'))),
						E('td', {}, occNode),
						E('td', {}, E('div', { 'class': 'zpon-bind-cell' }, btns))
					]);
				}))
			])
		]) : E('div', { 'class': 'zpon-empty' }, _('Waiting for OLT OMCI/OAM provisioning to push GEM/VLAN flows...'));

		return E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Provisioned XGEM / T-CONT / VLAN Flows')),
					E('div', { 'class': 'zpon-card-sub' }, _('Active OLT-pushed datapath mappings (%d entries) · One-click WAN, IPTV & D-13 bridge binding').format(flows.length))
				]),
				oltVlans ? api.pill('info', _('OLT VLANs: %s').format(oltVlans)) : ''
			]),
			bodyNode,
			flows.length ? E('div', { 'class': 'zpon-hint' },
				_('VID Derivation Rule (420 Driver): PASS uses %s.<VID>; PUSH_ANI (e.g. multicast UNI=Untagged, ANI=1) uses %s.<ANI_VID>; TRANSLATE defaults to %s.<ANI_VID> for zero-rewrite hardware offload; dual-side Untagged binds bare %s for WAN.').format(baseDev, baseDev, baseDev, baseDev)
			) : ''
		]);
	},

	buildL2BridgeCard: function(st) {
		var self = this;
		var l2 = st.l2br || {};
		var ctx = this.bindContext || {};
		var managed = Array.isArray(ctx.managed_bridges) ? ctx.managed_bridges : [];
		var slots = Array.isArray(l2.slots) ? l2.slots : [];
		var armed = api.flagOn(l2.ppu_armed);

		if (!managed.length && !slots.length && !armed)
			return '';

		var slotMap = {};
		slots.forEach(function(s) {
			if (s && s.bridge)
				slotMap[s.bridge] = s;
		});

		var mergedRows = [];
		var seen = {};
		managed.forEach(function(m) {
			seen[m.bridge] = true;
			mergedRows.push({ managed: m, slot: slotMap[m.bridge] || null });
		});
		slots.forEach(function(s) {
			if (s && s.bridge && !seen[s.bridge]) {
				seen[s.bridge] = true;
				mergedRows.push({ managed: null, slot: s });
			}
		});

		var fdbBadge = _('HW FDB: %d / %d').format(
			Number(l2.fdb_hw_programmed || 0),
			Number(l2.fdb_cache_used || 0)
		);
		var brLanList = Array.isArray(ctx.br_lan_ports) && ctx.br_lan_ports.length
			? ctx.br_lan_ports.join(', ')
			: '-';

		var bodyNode = mergedRows.length ? E('div', { 'class': 'zpon-table-wrap' }, [
			E('table', { 'class': 'zpon-table' }, [
				E('thead', {}, [
					E('tr', {}, [
						E('th', {}, _('Bridge')),
						E('th', {}, _('PON Port')),
						E('th', {}, _('LAN Trunk / Ports')),
						E('th', {}, _('UNI → ANI VLAN')),
						E('th', {}, _('GEM / USCH QID')),
						E('th', {}, _('HW FDB')),
						E('th', {}, _('HW GEM RX / TX')),
						E('th', {}, _('Actions'))
					])
				]),
				E('tbody', {}, mergedRows.map(function(row) {
					var m = row.managed;
					var s = row.slot;
					var brName = (m && m.bridge) || (s && s.bridge) || '-';

					var ponLabel = (s && s.pon_ifname) || (m && m.pon_dev) || '-';
					var mcDev = (s && s.mcast_ifname) || (m && m.mcast_dev) || '';
					if (mcDev)
						ponLabel += ' + ' + mcDev;

					var lanLabel = '-';
					if (m && Array.isArray(m.lan_ifnames) && m.lan_ifnames.length) {
						lanLabel = m.lan_ifnames.join(', ') + (m.mode === 'tagged' ? ' (Trunk)' : ' (' + _('Untagged') + ')');
					} else if (s && s.lan_ports) {
						lanLabel = s.lan_ports;
					}

					var vlanLabel;
					if (s) {
						var uniStr = s.uni_vid ? String(s.uni_vid) : 'Untagged';
						var actUpper = String(s.vlan_act || 'pass').toUpperCase();
						vlanLabel = uniStr + ' → ' + String(s.wire_vid || '-') +
							' (' + actUpper + ', P' + Number(s.pon_pcp || 0) + ')';
					} else if (m) {
						vlanLabel = (m.mode === 'tagged' ? ('VID ' + m.lan_vid) : 'Untagged') + ' → ' + String(m.vid);
					} else {
						vlanLabel = '-';
					}

					var gemLabel = s ? (String(s.gem_id || 0) + ' / Q' + String(s.usch_qid || 0)) : _('Pending O5 / Traffic');
					var fdbCell = s ? (String(s.fdb_hw_active || 0) + ' / ' + String(s.fdb_learned || 0)) : '0 / 0';
					var hwCnt = s
						? ((Number(s.tx_mon_slot) >= 0 || Number(s.rx_mon_slot) >= 0)
							? (api.fmtNum(s.drsmt_rx_pkts) + ' (' + api.fmtBytes(s.drsmt_rx_bytes) + ') / ' +
							   api.fmtNum(s.ugem_tx_pkts) + ' (' + api.fmtBytes(s.ugem_tx_bytes) + ')')
							: (api.fmtNum(l2.pon_sta_rx_pkts) + ' / ' + api.fmtNum(l2.pon_sta_tx_pkts)))
						: '-';

					var canUnbind = !!(m || /^br-pon-\d+$/.test(brName));
					var actBtn = canUnbind ? E('button', {
						'class': 'zpon-btn zpon-btn-xs zpon-btn-danger',
						'click': function() { self.openUnbindBridgeModal(m || { bridge: brName, vid: Number(brName.replace(/^br-pon-/, '')) }); }
					}, _('Unbind & Restore')) : E('span', { 'style': 'color:var(--zpon-text-muted);font-size:11.5px;' }, _('External'));

					return E('tr', {}, [
						E('td', { 'class': 'zpon-mono' }, E('strong', {}, brName)),
						E('td', { 'class': 'zpon-mono' }, ponLabel),
						E('td', { 'class': 'zpon-mono' }, lanLabel),
						E('td', { 'class': 'zpon-mono' }, vlanLabel),
						E('td', { 'class': 'zpon-mono' }, gemLabel),
						E('td', { 'class': 'zpon-mono' }, fdbCell),
						E('td', { 'class': 'zpon-mono' }, hwCnt),
						E('td', {}, actBtn)
					]);
				}))
			])
		]) : E('div', { 'class': 'zpon-empty' }, _('No pure-L2 optical bridge active.'));

		return E('section', { 'class': 'zpon-card' }, [
			E('div', { 'class': 'zpon-card-header' }, [
				E('div', {}, [
					E('h3', { 'class': 'zpon-card-title' }, _('Optical L2 Bridge Hardware Offload (D-13)')),
					E('div', { 'class': 'zpon-card-sub' }, _('Zero-CPU PPU wire-speed bridging for PPPoE, IPv4, IPv6, IPTV & VLAN trunks · br-lan management ports: %s').format(brLanList))
				]),
				E('div', { 'class': 'zpon-hero-meta' }, [
					api.pill(armed ? 'ok' : 'warn', armed ? _('PPU Armed') : _('Standby')),
					api.pill('info', fdbBadge)
				])
			]),
			bodyNode
		]);
	},

	detectMulticastVid: function(flows, baseDev, ctx) {
		var found = null;
		(flows || []).forEach(function(c) {
			if (!api.flagOn(c.multicast))
				return;
			var sp = resolveFlowSpec(c, baseDev);
			if (sp.vid !== null && !isDsaReserved(sp.vid, ctx) && found === null)
				found = sp.vid;
		});
		return found;
	},

	openWanBindModal: function(flow, spec, flows) {
		var self = this;
		var ctx = this.bindContext || {};
		var wan = ctx.wan || {};
		var iptv = ctx.iptv || {};
		var dsaBlocked = isDsaReserved(spec.vid, ctx);

		var conflictBridges = [];
		(ctx.managed_bridges || []).forEach(function(b) {
			if ((spec.vid !== null && Number(b.vid) === Number(spec.vid)) ||
			    (Array.isArray(b.ports) && b.ports.indexOf(spec.dev) !== -1)) {
				conflictBridges.push(b.bridge);
			}
		});
		var conflictIptv = !!(spec.vid !== null && iptv.enabled &&
			(String(iptv.vlan_id || '') === String(spec.vid) || String(iptv.mcast_vlan || '') === String(spec.vid)));
		var hasConflict = conflictBridges.length > 0 || conflictIptv;

		var draft = {
			proto: (wan.proto === 'dhcp' || wan.proto === 'pppoe') ? wan.proto : 'pppoe',
			username: wan.username || '',
			password: '',
			bindWan6: wan.exists ? !!wan.wan6_bound : true,
			detachConflict: false
		};

		var errBox = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var cliBox = E('pre', { 'class': 'zpon-cli-preview' });
		var userInp = E('input', {
			'class': 'zpon-form-input',
			'type': 'text',
			'placeholder': _('e.g. 0755xxxxxxxx@163.gd'),
			'value': draft.username,
			'input': function(ev) {
				draft.username = ev.target.value.trim();
				updatePreview();
			}
		});
		var passInp = E('input', {
			'class': 'zpon-form-input',
			'type': 'password',
			'placeholder': wan.has_password
				? _('Leave blank to keep existing password')
				: _('Enter PPPoE password'),
			'input': function(ev) {
				draft.password = ev.target.value;
				updatePreview();
			}
		});
		var pppoeGroup = E('div', {
			'class': 'zpon-form-grid',
			'style': draft.proto === 'pppoe' ? '' : 'display:none;'
		}, [
			E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('PPPoE Username')),
				E('div', { 'class': 'zpon-form-field' }, [userInp])
			]),
			E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('PPPoE Password')),
				E('div', { 'class': 'zpon-form-field' }, [
					passInp,
					wan.has_password ? E('div', { 'class': 'zpon-form-help' },
						_('An existing PPPoE password is saved in network.wan; leave blank to preserve it.')) : ''
				])
			])
		]);

		var protoSel = E('select', {
			'class': 'zpon-form-select',
			'change': function(ev) {
				draft.proto = ev.target.value;
				pppoeGroup.style.display = draft.proto === 'pppoe' ? '' : 'none';
				updatePreview();
			}
		}, [
			E('option', { 'value': 'pppoe', 'selected': draft.proto === 'pppoe' ? 'selected' : null },
				_('PPPoE Dial-up (Hardware Offloaded Router Mode)')),
			E('option', { 'value': 'dhcp', 'selected': draft.proto === 'dhcp' ? 'selected' : null },
				_('DHCP / IPoE Automatic Address'))
		]);

		var wan6Chk = E('input', {
			'type': 'checkbox',
			'checked': draft.bindWan6 ? 'checked' : null,
			'change': function(ev) {
				draft.bindWan6 = !!ev.target.checked;
				updatePreview();
			}
		});

		var submitBtn = E('button', {
			'class': 'zpon-btn zpon-btn-primary',
			'disabled': dsaBlocked ? 'disabled' : null,
			'click': function() {
				errBox.style.display = 'none';
				if (hasConflict && !draft.detachConflict) {
					errBox.textContent = _('Conflict protection: %s is currently occupied. Check automatic unbind above before saving.').format(spec.dev);
					errBox.style.display = '';
					return;
				}
				if (draft.proto === 'pppoe' && !draft.username) {
					errBox.textContent = _('Please enter the PPPoE username.');
					errBox.style.display = '';
					return;
				}
				if (draft.proto === 'pppoe' && !draft.password && !wan.has_password) {
					errBox.textContent = _('Please enter the PPPoE password.');
					errBox.style.display = '';
					return;
				}

				submitBtn.disabled = true;
				submitBtn.textContent = _('Applying...');
				self.busy = true;

				api.bindWan({
					dev: spec.dev,
					vid: spec.vid !== null ? spec.vid : 0,
					proto: draft.proto,
					username: draft.proto === 'pppoe' ? draft.username : '',
					password: draft.proto === 'pppoe' ? draft.password : '',
					bind_wan6: draft.bindWan6 ? 1 : 0,
					detach_conflict: draft.detachConflict ? 1 : 0
				}).then(function(res) {
					self.busy = false;
					ui.hideModal();
					var msg = _('WAN (%s) bound to %s and reloaded.').format(draft.proto.toUpperCase(), spec.dev);
					if (res && Array.isArray(res.restored_ports) && res.restored_ports.length)
						msg += ' ' + _('Restored ports to br-lan: %s.').format(res.restored_ports.join(', '));
					api.notify('info', msg);
					return self.refreshView();
				}).catch(function(err) {
					self.busy = false;
					submitBtn.disabled = false;
					submitBtn.textContent = _('Save & Reload WAN');
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Save & Reload WAN'));

		var conflictBanner = '';
		if (dsaBlocked) {
			conflictBanner = E('div', { 'class': 'zpon-modal-banner is-err' }, [
				E('strong', {}, _('Hardware Reserved S-VLAN Blocked:')),
				E('span', {}, _('VLAN %d belongs to internal switch reserved channels (%s) and cannot be bound as WAN.').format(
					spec.vid, (ctx.dsa_reserved_vids || []).join(', ')))
			]);
		} else if (hasConflict) {
			var parts = [];
			if (conflictBridges.length)
				parts.push(_('L2 Bridge (%s)').format(conflictBridges.join(', ')));
			if (conflictIptv)
				parts.push(_('IPTV Service'));
			conflictBanner = E('div', { 'class': 'zpon-modal-banner is-warn' }, [
				E('strong', {}, _('L2 / IPTV Binding Conflict Detected:')),
				E('span', {}, _('Interface %s is currently occupied by %s. L2 bridges and L3 WAN cannot share the same VLAN subinterface.').format(
					spec.dev, parts.join(' + '))),
				E('label', { 'class': 'zpon-check-label', 'style': 'margin-top:4px;font-weight:600;' }, [
					E('input', {
						'type': 'checkbox',
						'change': function(ev) {
							draft.detachConflict = !!ev.target.checked;
							updatePreview();
						}
					}),
					E('span', {}, _('Automatically unbind conflicting bridge / disable conflicting IPTV before binding WAN'))
				])
			]);
		}

		var translateBanner = spec.isTranslate ? E('div', { 'class': 'zpon-modal-banner is-warn' }, [
			E('strong', {}, _('OLT VLAN Translation: UNI %d ↔ ANI %d').format(spec.uniVid, spec.aniVid)),
			E('span', {}, _('Defaults to ANI VID (%s) so packets hit the 420 driver zero-rewrite hardware offload path.').format(spec.dev))
		]) : '';

		function updatePreview() {
			var lines = [
				't60g-pon-mgr bind-wan',
				'  dev=' + spec.dev + ' proto=' + draft.proto + ' bind_wan6=' + (draft.bindWan6 ? 1 : 0)
			];
			if (draft.proto === 'pppoe') {
				var pwDisp = draft.password ? '********' : (wan.has_password ? _('<keep existing>') : _('<required>'));
				lines.push('  username=' + (draft.username || _('<required>')) + ' password=' + pwDisp);
			}
			if (hasConflict)
				lines.push('  detach_conflict=' + (draft.detachConflict ? 1 : 0));
			cliBox.textContent = lines.join(' \\\n');
		}
		updatePreview();

		ui.showModal(_('Quick Bind WAN Interface'), [
			E('div', { 'class': 'zpon-modal-body' }, [
				E('div', { 'class': 'zpon-modal-sub' },
					_('Based on OLT flow GEM %s · Background 5s polling will not interrupt this dialog').format(String(flow.gem_id))),
				E('div', { 'class': 'zpon-modal-banner is-info' }, [
					E('div', {}, [
						E('strong', {}, _('Derived Device: %s').format(spec.dev)),
						' ',
						api.pill('info', spec.ruleTag)
					]),
					E('span', {}, spec.hint)
				]),
				translateBanner,
				conflictBanner,
				errBox,
				E('div', { 'class': 'zpon-form-grid' }, [
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('Target PON Device')),
						E('div', { 'class': 'zpon-form-field' }, [
							E('input', { 'class': 'zpon-form-input', 'type': 'text', 'readonly': 'readonly', 'value': spec.dev })
						])
					]),
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('Protocol (proto)')),
						E('div', { 'class': 'zpon-form-field' }, [protoSel])
					]),
					pppoeGroup,
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('IPv6 Companion')),
						E('div', { 'class': 'zpon-form-field' }, [
							E('label', { 'class': 'zpon-check-label' }, [
								wan6Chk,
								E('span', {}, _('Bind wan6 (DHCPv6 client on @wan)'))
							]),
							E('div', { 'class': 'zpon-form-help' },
								_('Lossless update: only updates network.wan / wan6 while preserving custom firewall rules, mwan3, Prism, and NPU-SQM.'))
						])
					])
				]),
				E('div', {}, [
					E('div', { 'class': 'zpon-form-help', 'style': 'margin-bottom:4px;font-weight:600;' },
						_('Controlled Backend Action Preview:')),
					cliBox
				]),
				E('div', { 'class': 'zpon-modal-foot' }, [
					E('span', { 'class': 'zpon-form-help' }, _('Executes ubus call network reload after commit')),
					E('div', { 'class': 'zpon-modal-foot-right' }, [
						E('button', { 'class': 'zpon-btn', 'click': ui.hideModal }, _('Cancel')),
						submitBtn
					])
				])
			])
		], 'zpon-modal');
	},

	openIptvBindModal: function(flow, spec, role, flows) {
		var self = this;
		var ctx = this.bindContext || {};
		var baseDev = this.getPonBaseDev(this.statusData || {});
		var iptv = ctx.iptv || {};
		var wan = ctx.wan || {};
		var dsaBlocked = isDsaReserved(spec.vid, ctx);
		var detectedMcVid = (role === 'unicast') ? this.detectMulticastVid(flows, baseDev, ctx) : null;
		if (detectedMcVid !== null && Number(detectedMcVid) === Number(spec.vid))
			detectedMcVid = null;

		var syncMc = (role === 'unicast' && detectedMcVid !== null && !iptv.mcast_vlan);
		var conflictWan = !!(role === 'unicast' && wan.exists && wan.auto && wan.device === spec.dev);
		var conflictBr = findManagedBridgesForVid(spec.vid, role === 'multicast', ctx);

		var errBox = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var cliBox = E('pre', { 'class': 'zpon-cli-preview' });

		function updatePreview() {
			if (role === 'multicast') {
				cliBox.textContent = 't60g-pon-mgr bind-iptv \\\n  role=multicast wan_dev=' + baseDev + ' mcast_vid=' + spec.vid;
			} else {
				cliBox.textContent = 't60g-pon-mgr bind-iptv \\\n  role=unicast wan_dev=' + baseDev + ' vid=' + spec.vid +
					(syncMc && detectedMcVid !== null ? (' mcast_vid=' + detectedMcVid) : '');
			}
		}
		updatePreview();

		var targetSummary = role === 'multicast'
			? ("zte_iptv.main.wan_dev='" + baseDev + "' + mcast_vlan='" + spec.vid + "'")
			: ("zte_iptv.main.wan_dev='" + baseDev + "' + vlan_id='" + spec.vid + "'");

		var formContainer = E('div', { 'class': 'zpon-form-grid' }, [
			E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('Target UCI Fields')),
				E('div', { 'class': 'zpon-form-field' }, [
					E('input', { 'class': 'zpon-form-input', 'type': 'text', 'readonly': 'readonly', 'value': targetSummary })
				])
			]),
			(role === 'unicast' && detectedMcVid !== null) ? E('div', { 'class': 'zpon-form-row' }, [
				E('label', { 'class': 'zpon-form-label' }, _('Companion Multicast')),
				E('div', { 'class': 'zpon-form-field' }, [
					E('label', { 'class': 'zpon-check-label' }, [
						E('input', {
							'type': 'checkbox',
							'checked': syncMc ? 'checked' : null,
							'change': function(ev) {
								syncMc = !!ev.target.checked;
								updatePreview();
							}
						}),
						E('span', {}, _('Also set detected multicast flow as mcast_vlan=%d').format(detectedMcVid))
					])
				])
			]) : '',
			E('div', {}, [
				E('div', { 'class': 'zpon-form-help', 'style': 'margin-bottom:4px;font-weight:600;' },
					_('Controlled Backend Action Preview:')),
				cliBox
			])
		]);

		var successContainer = E('div', { 'style': 'display:none;flex-direction:column;gap:12px;' });
		var footContainer = E('div', { 'class': 'zpon-modal-foot' });

		var submitBtn = E('button', {
			'class': 'zpon-btn zpon-btn-primary',
			'disabled': dsaBlocked ? 'disabled' : null,
			'click': function() {
				errBox.style.display = 'none';
				submitBtn.disabled = true;
				submitBtn.textContent = _('Saving...');
				self.busy = true;

				var payload = {
					role: role,
					wan_dev: baseDev,
					vid: spec.vid
				};
				if (role === 'multicast')
					payload.mcast_vid = spec.vid;
				else if (syncMc && detectedMcVid !== null)
					payload.mcast_vid = detectedMcVid;

				api.bindIptv(payload).then(function(res) {
					self.busy = false;
					self.refreshView();

					formContainer.style.display = 'none';
					successContainer.style.display = 'flex';
					var summaryParts = ["wan_dev='" + (res.wan_dev || baseDev) + "'"];
					if (res.vlan_id)
						summaryParts.push("vlan_id='" + res.vlan_id + "'");
					if (res.mcast_vlan)
						summaryParts.push("mcast_vlan='" + res.mcast_vlan + "'");

					dom.content(successContainer, [
						E('div', { 'class': 'zpon-modal-banner is-ok' }, [
							E('strong', {}, _('Parameters written to /etc/config/zte_iptv')),
							E('span', {}, _('Current prefilled config: %s').format(summaryParts.join(', ')))
						]),
						E('div', { 'class': 'zpon-form-help' },
							_('Next step: open Network → ZTE IPTV to choose the topology mode, configure Option 60 / DHCP authentication if required, and click Save & Apply.'))
					]);

					dom.content(footContainer, [
						E('span', { 'class': 'zpon-form-help' }, L.url('admin/network/zte-iptv')),
						E('div', { 'class': 'zpon-modal-foot-right' }, [
							E('button', { 'class': 'zpon-btn', 'click': ui.hideModal }, _('Stay on Current Page')),
							E('button', {
								'class': 'zpon-btn zpon-btn-primary',
								'click': function() {
									ui.hideModal();
									window.location.href = L.url('admin/network/zte-iptv');
								}
							}, _('Open ZTE IPTV Settings →'))
						])
					]);
				}).catch(function(err) {
					self.busy = false;
					submitBtn.disabled = false;
					submitBtn.textContent = _('Write IPTV Config');
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Write IPTV Config'));

		dom.content(footContainer, [
			E('span', { 'class': 'zpon-form-help' }, _('Pre-fills UCI parameters without disrupting active links')),
			E('div', { 'class': 'zpon-modal-foot-right' }, [
				E('button', { 'class': 'zpon-btn', 'click': ui.hideModal }, _('Cancel')),
				submitBtn
			])
		]);

		var warnBanner = '';
		if (conflictWan || conflictBr.length) {
			var holder = conflictWan ? _('primary WAN') : conflictBr.map(function(b) { return b.bridge; }).join(', ');
			warnBanner = E('div', { 'class': 'zpon-modal-banner is-warn' }, [
				E('strong', {}, _('Occupancy Notice:')),
				E('span', {}, _('%s is currently used by %s. Pre-filling UCI parameters will not drop traffic now, but please resolve conflicts before enabling IPTV.').format(spec.dev, holder))
			]);
		}

		var translateBanner = spec.isTranslate ? E('div', { 'class': 'zpon-modal-banner is-warn' }, [
			E('strong', {}, _('OLT VLAN Translation: UNI %d ↔ ANI %d').format(spec.uniVid, spec.aniVid)),
			E('span', {}, _('Uses ANI VID %d so zte-iptv-ctl binds %s.%d on the zero-rewrite path.').format(spec.vid, baseDev, spec.vid))
		]) : '';

		ui.showModal(
			role === 'multicast' ? _('Bind IPTV Multicast VLAN') : _('Bind IPTV Service VLAN'),
			[
				E('div', { 'class': 'zpon-modal-body' }, [
					E('div', { 'class': 'zpon-modal-sub' },
						_('One-click parameter handoff to luci-app-zte-iptv without duplicating DHCP Option 60 forms')),
					E('div', { 'class': 'zpon-modal-banner is-info' }, [
						E('div', {}, [
							E('strong', {}, _('Extracted Numerical VID: %d').format(spec.vid)),
							' ',
							api.pill('purple', spec.ruleTag)
						]),
						E('span', {}, spec.hint)
					]),
					translateBanner,
					warnBanner,
					errBox,
					formContainer,
					successContainer,
					footContainer
				])
			],
			'zpon-modal'
		);
	},

	openBridgeBindModal: function(flow, spec, flows) {
		var self = this;
		var ctx = this.bindContext || {};
		var baseDev = this.getPonBaseDev(this.statusData || {});
		var maxBridges = Number(ctx.max_l2_bridges || 4);
		var dsaBlocked = isDsaReserved(spec.vid, ctx);
		var targetBrName = 'br-pon-' + spec.vid;

		var existingBr = null;
		(ctx.managed_bridges || []).forEach(function(b) {
			if (Number(b.vid) === Number(spec.vid))
				existingBr = b;
		});

		var detectedMcVid = this.detectMulticastVid(flows, baseDev, ctx);
		if (detectedMcVid !== null && Number(detectedMcVid) === Number(spec.vid))
			detectedMcVid = null;

		var mcUsedByOther = null;
		if (detectedMcVid !== null) {
			(ctx.managed_bridges || []).forEach(function(b) {
				if (Number(b.vid) !== Number(spec.vid) && Number(b.mcast_vid) === Number(detectedMcVid))
					mcUsedByOther = b.bridge;
			});
		}

		var otherUnicast = [];
		var seenExtra = {};
		(flows || []).forEach(function(c) {
			if (api.flagOn(c.multicast))
				return;
			var sp = resolveFlowSpec(c, baseDev);
			if (sp.vid === null || Number(sp.vid) === Number(spec.vid) || isDsaReserved(sp.vid, ctx))
				return;
			if (seenExtra[sp.vid])
				return;
			seenExtra[sp.vid] = true;
			otherUnicast.push({
				vid: Number(sp.vid),
				dev: sp.dev,
				gemId: c.gem_id
			});
		});

		var lanPool = Array.isArray(ctx.lan_pool) ? ctx.lan_pool : [];
		var brLanPorts = Array.isArray(ctx.br_lan_ports) ? ctx.br_lan_ports.slice() : [];

		var defaultPorts = [];
		if (existingBr && Array.isArray(existingBr.lan_ports) && existingBr.lan_ports.length) {
			defaultPorts = existingBr.lan_ports.slice();
		} else {
			var candidatesInBrLan = lanPool.filter(function(p) {
				return p.in_br_lan && !p.in_br_iptv && !p.other_bridge && !p.is_wan && !p.in_managed_bridge;
			});
			if (candidatesInBrLan.length > 1)
				defaultPorts = [candidatesInBrLan[candidatesInBrLan.length - 1].name];
		}

		var extraLanMap = {};
		otherUnicast.forEach(function(u) {
			extraLanMap[u.vid] = String(u.vid);
		});

		var draft = {
			mode: existingBr ? (existingBr.mode === 'tagged' ? 'tagged' : 'untagged') : 'untagged',
			lanVid: String((existingBr && existingBr.lan_vid) ? existingBr.lan_vid : spec.vid),
			selectedPorts: defaultPorts,
			extraSelected: {},
			extraLanVids: extraLanMap,
			includeMcast: existingBr ? (Number(existingBr.mcast_vid) > 0) : false,
			mcastVid: (existingBr && Number(existingBr.mcast_vid) > 0) ? Number(existingBr.mcast_vid) : detectedMcVid,
			detachWan: false
		};

		var bannerZone = E('div', { 'style': 'display:flex;flex-direction:column;gap:8px;' });
		var errBox = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var portsWrap = E('div', { 'class': 'zpon-form-field' });
		var cliBox = E('pre', { 'class': 'zpon-cli-preview' });

		var lanVidInp = E('input', {
			'class': 'zpon-form-input',
			'type': 'number',
			'min': '1',
			'max': '4094',
			'value': draft.lanVid,
			'input': function(ev) {
				draft.lanVid = ev.target.value.trim();
				evaluateState(false);
			}
		});

		var lanVidRow = E('div', { 'class': 'zpon-form-row' }, [
			E('label', { 'class': 'zpon-form-label' }, _('LAN Trunk VID')),
			E('div', { 'class': 'zpon-form-field' }, [
				lanVidInp,
				E('div', { 'class': 'zpon-form-help' },
					_('802.1Q VLAN tag emitted on selected LAN port(s) (<port>.<LAN_VID>); defaults to %d while keeping untagged br-lan intact.').format(spec.vid))
			])
		]);

		var extraRow = otherUnicast.length ? E('div', { 'class': 'zpon-form-row' }, [
			E('label', { 'class': 'zpon-form-label' }, _('Batch Trunk VLANs')),
			E('div', { 'class': 'zpon-form-field' }, [
				E('div', { 'class': 'zpon-extra-vlan-list' }, otherUnicast.map(function(item) {
					var chk = E('input', {
						'type': 'checkbox',
						'checked': draft.extraSelected[item.vid] ? 'checked' : null,
						'change': function(ev) {
							draft.extraSelected[item.vid] = !!ev.target.checked;
							evaluateState(true);
						}
					});
					var evInp = E('input', {
						'class': 'zpon-form-input',
						'type': 'number',
						'min': '1',
						'max': '4094',
						'style': 'width:92px;padding:4px 8px;font-size:12px;',
						'value': draft.extraLanVids[item.vid],
						'input': function(ev) {
							draft.extraLanVids[item.vid] = ev.target.value.trim();
							evaluateState(false);
						}
					});
					return E('div', { 'class': 'zpon-extra-vlan-row' }, [
						E('label', { 'class': 'zpon-check-label', 'style': 'font-weight:600;' }, [
							chk,
							E('span', { 'class': 'zpon-mono' }, item.dev + ' (GEM ' + item.gemId + ')')
						]),
						E('span', { 'style': 'color:var(--zpon-text-muted);' }, _('→ LAN VID:')),
						evInp
					]);
				})),
				E('div', { 'class': 'zpon-form-help' },
					_('Creates an independent hardware-offloaded br-pon-<VID> per checked VLAN on the same Trunk cable (single-wire multi-service #15).'))
			])
		]) : '';

		var modeSel = E('select', {
			'class': 'zpon-form-select',
			'change': function(ev) {
				draft.mode = ev.target.value;
				evaluateState(true);
			}
		}, [
			E('option', { 'value': 'untagged', 'selected': draft.mode === 'untagged' ? 'selected' : null },
				_('Mode A: Untagged Direct — Standard Optical Bridge (Downstream router dials PPPoE without VLAN)')),
			E('option', { 'value': 'tagged', 'selected': draft.mode === 'tagged' ? 'selected' : null },
				_('Mode B: Tagged Trunk — Single-Wire Multi-Service (Downstream router tags VLANs; keeps br-lan)'))
		]);

		var mcastRow = (draft.mcastVid !== null && draft.mcastVid !== undefined) ? E('div', { 'class': 'zpon-form-row' }, [
			E('label', { 'class': 'zpon-form-label' }, _('Multicast Stream')),
			E('div', { 'class': 'zpon-form-field' }, [
				E('label', { 'class': 'zpon-check-label' }, [
					E('input', {
						'type': 'checkbox',
						'checked': draft.includeMcast ? 'checked' : null,
						'disabled': mcUsedByOther ? 'disabled' : null,
						'change': function(ev) {
							draft.includeMcast = !!ev.target.checked;
							evaluateState(false);
						}
					}),
					E('span', {}, _('Join multicast %s.%d into %s (sets learning=0 & unicast_flood=0)').format(
						baseDev, draft.mcastVid, targetBrName))
				]),
				mcUsedByOther ? E('div', { 'class': 'zpon-form-help', 'style': 'color:var(--zpon-warn);' },
					_('Multicast %s.%d is already attached to %s.').format(baseDev, draft.mcastVid, mcUsedByOther)) : ''
			])
		]) : '';

		var submitBtn = E('button', {
			'class': 'zpon-btn zpon-btn-primary',
			'click': function() {
				var stCheck = computeValidation();
				errBox.style.display = 'none';
				if (!stCheck.canSubmit) {
					errBox.textContent = stCheck.blockReason || _('Please resolve the configuration errors above before submitting.');
					errBox.style.display = '';
					return;
				}

				submitBtn.disabled = true;
				submitBtn.textContent = _('Creating...');
				self.busy = true;

				var payload = {
					mode: draft.mode,
					vid: spec.vid,
					ports: draft.selectedPorts.join(' '),
					detach_wan: draft.detachWan ? 1 : 0
				};
				if (draft.mode === 'tagged') {
					payload.lan_vid = Number(draft.lanVid);
					if (stCheck.extraPairs.length)
						payload.extra_vids = stCheck.extraPairs.join(',');
				}
				if (draft.includeMcast && draft.mcastVid)
					payload.mcast_vid = draft.mcastVid;

				api.bindBridge(payload).then(function(res) {
					self.busy = false;
					ui.hideModal();
					var brs = (res && Array.isArray(res.bridges) && res.bridges.length) ? res.bridges.join(', ') : targetBrName;
					var msg = _('Created D-13 optical L2 bridge: %s.').format(brs);
					if (res && Array.isArray(res.restored_ports) && res.restored_ports.length)
						msg += ' ' + _('Restored ports to br-lan: %s.').format(res.restored_ports.join(', '));
					api.notify('info', msg);
					return self.refreshView();
				}).catch(function(err) {
					self.busy = false;
					submitBtn.disabled = false;
					submitBtn.textContent = _('Apply D-13 Bridge');
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Apply D-13 Bridge'));

		function getPortDisableReason(p, batchVids) {
			if (p.in_br_iptv)
				return _('Occupied by br-iptv');
			if (p.other_bridge)
				return _('Occupied by %s').format(p.other_bridge);
			if (p.is_wan)
				return _('Used as Ethernet WAN');
			if (draft.mode === 'untagged') {
				if (p.in_managed_bridge && p.in_managed_bridge !== targetBrName)
					return _('Occupied by %s').format(p.in_managed_bridge);
				var otherTags = (p.tagged_bridges || []).filter(function(tb) {
					return Number(tb.vid) !== Number(spec.vid);
				});
				if (otherTags.length)
					return _('Has Trunk %s').format(otherTags[0].ifname);
			} else {
				if (p.in_managed_bridge && batchVids.indexOf(Number(String(p.in_managed_bridge).replace(/^br-pon-/, ''))) === -1)
					return _('Untagged in %s').format(p.in_managed_bridge);
			}
			return '';
		}

		function computeValidation() {
			var batchPonVids = [Number(spec.vid)];
			var batchLanVids = [];
			var extraPairs = [];
			var vidError = '';

			if (draft.mode === 'tagged') {
				var mainLv = Number(draft.lanVid);
				if (!isValidVidNum(mainLv))
					vidError = _('LAN Trunk VID must be an integer between 1 and 4094.');
				else if (isDsaReserved(mainLv, ctx))
					vidError = _('LAN Trunk VID %d conflicts with reserved internal switch S-VLANs (%s).').format(
						mainLv, (ctx.dsa_reserved_vids || []).join(', '));
				else
					batchLanVids.push(mainLv);

				otherUnicast.forEach(function(item) {
					if (!draft.extraSelected[item.vid])
						return;
					batchPonVids.push(Number(item.vid));
					var elv = Number(draft.extraLanVids[item.vid]);
					if (!vidError) {
						if (!isValidVidNum(elv))
							vidError = _('Extra VLAN %d has an invalid LAN Trunk VID (1–4094).').format(item.vid);
						else if (isDsaReserved(elv, ctx))
							vidError = _('Extra LAN Trunk VID %d conflicts with reserved switch S-VLANs.').format(elv);
						else if (batchLanVids.indexOf(elv) !== -1)
							vidError = _('Duplicate LAN Trunk VID (%d) across bridged flows; each VLAN needs a distinct LAN VID.').format(elv);
					}
					batchLanVids.push(elv);
					extraPairs.push(item.vid + ':' + elv);
				});
			}

			var unionVids = batchPonVids.slice();
			(ctx.managed_bridges || []).forEach(function(b) {
				var bv = Number(b.vid);
				if (unionVids.indexOf(bv) === -1)
					unionVids.push(bv);
			});
			var overMaxBridges = unionVids.length > maxBridges;

			var availManagementPool = brLanPorts.slice();
			if (existingBr && existingBr.mode === 'untagged' && Array.isArray(existingBr.lan_ports)) {
				existingBr.lan_ports.forEach(function(pName) {
					if (availManagementPool.indexOf(pName) === -1)
						availManagementPool.push(pName);
				});
			}
			var remainingBrLan = draft.mode === 'untagged'
				? availManagementPool.filter(function(pName) { return draft.selectedPorts.indexOf(pName) === -1; })
				: brLanPorts.slice();
			var lockTriggered = (draft.mode === 'untagged') && remainingBrLan.length < 1;

			var portConflictErr = '';
			if (draft.mode === 'tagged' && !vidError) {
				draft.selectedPorts.forEach(function(pName) {
					var pObj = lanPool.filter(function(x) { return x.name === pName; })[0];
					if (!pObj || !Array.isArray(pObj.tagged_bridges))
						return;
					pObj.tagged_bridges.forEach(function(tb) {
						if (batchPonVids.indexOf(Number(tb.vid)) !== -1)
							return;
						if (batchLanVids.indexOf(Number(tb.lan_vid)) !== -1 && !portConflictErr) {
							portConflictErr = _('Subinterface %s.%d is already occupied by %s.').format(
								pName, tb.lan_vid, tb.bridge);
						}
					});
				});
			}

			var wan = ctx.wan || {};
			var checkVids = batchPonVids.slice();
			if (draft.includeMcast && draft.mcastVid)
				checkVids.push(Number(draft.mcastVid));
			var wanConflictDev = '';
			if (wan.exists && wan.auto && wan.device) {
				checkVids.forEach(function(v) {
					if (wan.device === (baseDev + '.' + v))
						wanConflictDev = wan.device;
				});
			}

			var blockReason = '';
			if (dsaBlocked)
				blockReason = _('VLAN %d conflicts with reserved switch S-VLANs.').format(spec.vid);
			else if (overMaxBridges)
				blockReason = _('Exceeds the hardware limit of %d concurrent D-13 optical bridges (%d requested).').format(maxBridges, unionVids.length);
			else if (vidError)
				blockReason = vidError;
			else if (!draft.selectedPorts.length)
				blockReason = _('Please select at least 1 physical LAN port.');
			else if (lockTriggered)
				blockReason = _('Anti-lockout guard: br-lan must retain at least 1 physical management port.');
			else if (portConflictErr)
				blockReason = portConflictErr;
			else if (wanConflictDev && !draft.detachWan)
				blockReason = _('%s is currently active on network.wan; check disable WAN above to switch to L2 bridge.').format(wanConflictDev);

			return {
				batchPonVids: batchPonVids,
				extraPairs: extraPairs,
				overMaxBridges: overMaxBridges,
				totalBridges: unionVids.length,
				remainingBrLan: remainingBrLan,
				lockTriggered: lockTriggered,
				vidError: vidError,
				portConflictErr: portConflictErr,
				wanConflictDev: wanConflictDev,
				canSubmit: !blockReason,
				blockReason: blockReason
			};
		}

		function renderPortsGrid(stCheck) {
			var filteredSelected = [];
			var chipNodes = lanPool.map(function(p) {
				var disReason = getPortDisableReason(p, stCheck.batchPonVids);
				var isSel = !disReason && draft.selectedPorts.indexOf(p.name) !== -1;
				if (isSel)
					filteredSelected.push(p.name);

				var roleDesc = disReason;
				if (!roleDesc) {
					if (p.in_br_lan)
						roleDesc = _('In br-lan');
					else if (p.in_managed_bridge)
						roleDesc = _('In %s').format(p.in_managed_bridge);
					else
						roleDesc = _('Idle');
				}
				var speedLabel = p.carrier && p.speed > 0 ? (p.speed + 'M') : _('Down');

				return E('div', {
					'class': 'zpon-port-chip' + (isSel ? ' is-selected' : '') + (disReason ? ' is-disabled' : ''),
					'click': disReason ? null : function() {
						var idx = draft.selectedPorts.indexOf(p.name);
						if (idx === -1)
							draft.selectedPorts.push(p.name);
						else
							draft.selectedPorts.splice(idx, 1);
						evaluateState(true);
					}
				}, [
					E('div', { 'class': 'zpon-port-chip-top' }, [
						E('span', {}, p.name),
						E('span', {
							'style': 'font-size:10.5px;color:' + (p.carrier ? 'var(--zpon-ok)' : 'var(--zpon-text-muted)') + ';'
						}, speedLabel)
					]),
					E('div', { 'class': 'zpon-port-chip-role' }, roleDesc)
				]);
			});
			draft.selectedPorts = filteredSelected;

			var helpNode = draft.mode === 'untagged'
				? E('div', { 'class': 'zpon-form-help' }, [
					_('Selected port(s) are pulled from br-lan; remaining br-lan management ports: '),
					E('strong', {}, stCheck.remainingBrLan.length
						? stCheck.remainingBrLan.join(', ')
						: _('0 (blocked by anti-lockout guard!)'))
				])
				: E('div', { 'class': 'zpon-form-help' },
					_('Tagged Trunk mode keeps physical port(s) inside br-lan for management while creating explicit <port>.<LAN_VID> 802.1Q devices.'));

			dom.content(portsWrap, [
				E('div', { 'class': 'zpon-port-grid' }, chipNodes),
				helpNode
			]);
		}

		function evaluateState(rebuildPorts) {
			lanVidRow.style.display = draft.mode === 'tagged' ? '' : 'none';
			if (extraRow)
				extraRow.style.display = draft.mode === 'tagged' ? '' : 'none';

			var stCheck = computeValidation();
			if (rebuildPorts) {
				renderPortsGrid(stCheck);
				stCheck = computeValidation();
			}

			var banners = [];
			if (dsaBlocked) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('Hardware Reserved S-VLAN Blocked:')),
					E('span', {}, _('VLAN %d conflicts with reserved internal switch channels (%s).').format(
						spec.vid, (ctx.dsa_reserved_vids || []).join(', ')))
				]));
			}
			if (stCheck.overMaxBridges) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('Bridge Instance Limit Reached:')),
					E('span', {}, _('Up to %d concurrent D-13 hardware bridges are supported (%d requested). Unbind an unused bridge first.').format(
						maxBridges, stCheck.totalBridges))
				]));
			}
			if (stCheck.lockTriggered) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('Anti-Lockout Protection Triggered:')),
					E('span', {}, _('Cannot pull the last physical management port out of br-lan! Leave at least 1 LAN port unselected.'))
				]));
			}
			if (stCheck.vidError || stCheck.portConflictErr) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-err' }, [
					E('strong', {}, _('VLAN / Trunk Conflict:')),
					E('span', {}, stCheck.vidError || stCheck.portConflictErr)
				]));
			}
			if (stCheck.wanConflictDev) {
				banners.push(E('div', { 'class': 'zpon-modal-banner is-warn' }, [
					E('strong', {}, _('L3 WAN Mutual Exclusion:')),
					E('span', {}, _('%s is currently active on this device\'s network.wan. Disable local WAN to hand PPPoE over to a downstream router.').format(
						stCheck.wanConflictDev)),
					E('label', { 'class': 'zpon-check-label', 'style': 'margin-top:4px;font-weight:600;' }, [
						E('input', {
							'type': 'checkbox',
							'checked': draft.detachWan ? 'checked' : null,
							'change': function(ev) {
								draft.detachWan = !!ev.target.checked;
								evaluateState(false);
							}
						}),
						E('span', {}, _('Disable local network.wan (auto=0) before activating pure-L2 bridge'))
					])
				]));
			}
			dom.content(bannerZone, banners);

			var cliLines = [
				't60g-pon-mgr bind-bridge',
				'  mode=' + draft.mode + ' vid=' + spec.vid +
				(draft.mode === 'tagged' ? (' lan_vid=' + (draft.lanVid || '?')) : ''),
				'  ports="' + (draft.selectedPorts.join(' ') || _('<none>')) + '"'
			];
			if (draft.mode === 'tagged' && stCheck.extraPairs.length)
				cliLines.push('  extra_vids="' + stCheck.extraPairs.join(',') + '"');
			if (draft.includeMcast && draft.mcastVid)
				cliLines.push('  mcast_vid=' + draft.mcastVid);
			if (stCheck.wanConflictDev)
				cliLines.push('  detach_wan=' + (draft.detachWan ? 1 : 0));
			cliBox.textContent = cliLines.join(' \\\n');

			submitBtn.disabled = !stCheck.canSubmit;
		}

		evaluateState(true);

		var translateBanner = spec.isTranslate ? E('div', { 'class': 'zpon-modal-banner is-warn' }, [
			E('strong', {}, _('OLT VLAN Translation: UNI %d ↔ ANI %d').format(spec.uniVid, spec.aniVid)),
			E('span', {}, _('Bridges ANI subinterface %s for D-13 PPU PC 607 wire-speed forwarding.').format(spec.dev))
		]) : '';

		ui.showModal(_('Configure D-13 Optical L2 Bridge / Trunk'), [
			E('div', { 'class': 'zpon-modal-body' }, [
				E('div', { 'class': 'zpon-modal-sub' },
					_('PPU PC 607 zero-CPU wire-speed bridge for PPPoE, IPv4, IPv6 & single-wire VLAN Trunk (max %d bridges)').format(maxBridges)),
				E('div', { 'class': 'zpon-modal-banner is-info' }, [
					E('div', {}, [
						E('strong', {}, _('Primary Flow: %s → %s').format(spec.dev, targetBrName)),
						' ',
						api.pill('ok', _('SPA_ONU_MAC Excluded · Downstream MAC Clone Ready'))
					]),
					E('span', {}, spec.hint)
				]),
				translateBanner,
				bannerZone,
				errBox,
				E('div', { 'class': 'zpon-form-grid' }, [
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('LAN Encapsulation')),
						E('div', { 'class': 'zpon-form-field' }, [modeSel])
					]),
					lanVidRow,
					E('div', { 'class': 'zpon-form-row' }, [
						E('label', { 'class': 'zpon-form-label' }, _('Physical LAN Ports')),
						portsWrap
					]),
					extraRow,
					mcastRow
				]),
				E('div', {}, [
					E('div', { 'class': 'zpon-form-help', 'style': 'margin-bottom:4px;font-weight:600;' },
						_('Controlled Backend Action Preview:')),
					cliBox
				]),
				E('div', { 'class': 'zpon-modal-foot' }, [
					E('span', { 'class': 'zpon-form-help' }, _('Active bridges appear immediately in the D-13 card below')),
					E('div', { 'class': 'zpon-modal-foot-right' }, [
						E('button', { 'class': 'zpon-btn', 'click': ui.hideModal }, _('Cancel')),
						submitBtn
					])
				])
			])
		], 'zpon-modal');
	},

	openUnbindBridgeModal: function(brInfo) {
		var self = this;
		var brName = (brInfo && brInfo.bridge) || ('br-pon-' + brInfo.vid);
		var vid = brInfo && brInfo.vid ? Number(brInfo.vid) : Number(String(brName).replace(/^br-pon-/, ''));
		var isTagged = brInfo && brInfo.mode === 'tagged';
		var lanDesc = (brInfo && Array.isArray(brInfo.lan_ifnames) && brInfo.lan_ifnames.length)
			? brInfo.lan_ifnames.join(', ')
			: ((brInfo && Array.isArray(brInfo.lan_ports) && brInfo.lan_ports.length) ? brInfo.lan_ports.join(', ') : '-');

		var errBox = E('div', { 'class': 'zpon-modal-banner is-err', 'style': 'display:none;' });
		var confirmBtn = E('button', {
			'class': 'zpon-btn zpon-btn-danger',
			'click': function() {
				errBox.style.display = 'none';
				confirmBtn.disabled = true;
				confirmBtn.textContent = _('Unbinding...');
				self.busy = true;

				api.unbindBridge({ vid: vid, bridge: brName }).then(function(res) {
					self.busy = false;
					ui.hideModal();
					var msg = _('Unbound optical L2 bridge %s.').format(brName);
					if (res && Array.isArray(res.restored_ports) && res.restored_ports.length)
						msg += ' ' + _('Restored ports to br-lan: %s.').format(res.restored_ports.join(', '));
					api.notify('info', msg);
					return self.refreshView();
				}).catch(function(err) {
					self.busy = false;
					confirmBtn.disabled = false;
					confirmBtn.textContent = _('Unbind & Restore');
					errBox.textContent = err && err.message ? err.message : String(err);
					errBox.style.display = '';
				});
			}
		}, _('Unbind & Restore'));

		ui.showModal(_('Unbind D-13 Optical Bridge'), [
			E('div', { 'class': 'zpon-modal-body' }, [
				E('div', { 'class': 'zpon-modal-sub' },
					_('Remove pure-L2 transparent bridge %s and reconcile physical LAN port assignments').format(brName)),
				E('div', { 'class': 'zpon-modal-banner is-warn' }, [
					E('strong', {}, _('Target Bridge: %s (VLAN %d)').format(brName, vid)),
					E('span', {}, isTagged
						? _('Tagged Trunk subinterface(s) (%s) will be removed cleanly while physical LAN ports remain attached to br-lan.').format(lanDesc)
						: _('Pulled physical LAN port(s) (%s) will be losslessly restored back to br-lan with original VLAN port suffixes preserved.').format(lanDesc))
				]),
				errBox,
				E('div', { 'class': 'zpon-modal-foot' }, [
					E('span', { 'class': 'zpon-form-help' }, _('Executes ubus call network reload after cleanup')),
					E('div', { 'class': 'zpon-modal-foot-right' }, [
						E('button', { 'class': 'zpon-btn', 'click': ui.hideModal }, _('Cancel')),
						confirmBtn
					])
				])
			])
		], 'zpon-modal');
	},

	buildDashboard: function() {
		var st = this.statusData || {};
		return [
			this.buildHeroCard(st),
			this.buildOpticalCard(st),
			this.buildTelemetryGrid(st),
			this.buildFlowsCard(st),
			this.buildL2BridgeCard(st),
			this.buildNetdevsCard(st)
		];
	},

	render: function(res) {
		var self = this;
		var pair = (res && res[0]) || [{}, [], {}];
		this.statusData = pair[0] || {};
		this.wanIfaces = Array.isArray(pair[1]) ? pair[1] : [];
		this.bindContext = pair[2] || {};

		this.rootEl = E('div', { 'class': 'zpon-root' }, this.buildDashboard());

		poll.add(function() {
			if (!self.autoPoll)
				return Promise.resolve();
			return self.refreshView();
		}, 5);

		return this.rootEl;
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
