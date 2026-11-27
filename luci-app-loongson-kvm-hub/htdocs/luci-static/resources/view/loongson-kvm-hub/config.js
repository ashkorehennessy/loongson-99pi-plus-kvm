'use strict';
'require dom';
'require form';
'require poll';
'require rpc';
'require uci';
'require ui';
'require view';

const callServiceList = rpc.declare({
	object: 'service',
	method: 'list',
	params: [ 'name' ],
	expect: { '': {} }
});

const callInitAction = rpc.declare({
	object: 'luci',
	method: 'setInitAction',
	params: [ 'name', 'action' ],
	expect: { result: false }
});

function getStatus() {
	return Promise.all([
		L.resolveDefault(callServiceList('kvm-hub'), {}),
		fetch('/kvm/hub-status.json', { cache: 'no-store' })
			.then((r) => r.ok ? r.json() : null)
			.catch(() => null)
	]).then(function(results) {
		const inst = results[0]?.['kvm-hub']?.instances || {};
		return {
			running: inst?.hub?.running === true,
			hub: results[1]
		};
	});
}

function badge(label, ok, text) {
	return E('span', {
		'style': 'display:inline-block;margin-right:1.4em;color:' + (ok ? 'green' : 'red')
	}, [ E('strong', {}, [ label + ': ' + text ]) ]);
}

return view.extend({
	load() {
		return Promise.all([ uci.load('kvm-hub') ]);
	},

	render(data) {
		let m, s, o;
		const wsPort = uci.get(data[0], 'main', 'listen_port') || '8081';

		m = new form.Map('kvm-hub', _('N5105 KVM Hub (H.264 Cascade)'),
			_('Take exclusive control of a Loongson 99Pi Plus edge node and hardware-transcode its LAN MJPEG stream into H.264 via Intel VAAPI.'));

		s = m.section(form.TypedSection);
		s.anonymous = true;
		s.render = function() {
			const state = E('span', { 'id': 'kvm_hub_status' }, [ _('Collecting data…') ]);
			const toggleBtn = (action, label) => E('button', {
				'class': 'btn cbi-button cbi-button-action',
				'click': function(ev) {
					ev.preventDefault();
					ev.currentTarget.disabled = true;
					return callInitAction('kvm-hub', action).then(function() {
						ui.addNotification(null, E('p', {}, [ _('Action applied: ') + action ]));
					}).catch(function(err) {
						ui.addNotification(null, E('p', {}, [ err.message ]), 'error');
					}).finally(function() {
						ev.currentTarget.disabled = false;
					});
				}
			}, [ label ]);

			poll.add(function() {
				return getStatus().then(function(st) {
					const h = st.hub;
					const items = [
						badge(_('Hub'), st.running, st.running ? _('RUNNING') : _('STOPPED'))
					];
					if (st.running && h) {
						items.push(badge(_('99Pi Takeover'), !!h.edge_registered,
							h.edge_registered ? _('ACTIVE') : _('CONNECTING')));
						items.push(badge(_('VAAPI'), !!h.transcoding,
							h.transcoding ? (_('ACTIVE') + ' (' + (h.preset || '') + ')') : _('IDLE')));
					}
					dom.content(state, items);
				});
			});

			return E('div', { 'class': 'cbi-section' }, [
				E('p', {}, [ state ]),
				E('p', {}, [
					E('a', {
						'class': 'btn cbi-button cbi-button-apply',
						'href': window.location.origin + '/kvm/?ws_port=' + encodeURIComponent(wsPort),
						'target': '_blank',
						'rel': 'noreferrer noopener'
					}, [ _('Open H.264 KVM') ]),
					' ', toggleBtn('restart', _('Restart Hub')),
					' ', toggleBtn('stop', _('Stop Hub (Release 99Pi)'))
				])
			]);
		};

		s = m.section(form.NamedSection, 'main', 'kvm_hub', _('Settings'));
		s.addremove = false;

		o = s.option(form.Flag, 'enabled', _('Enable Cascade Hub'),
			_('When stopped or disabled, the 99Pi Plus automatically falls back to standalone low-bitrate mode.'));
		o.default = o.enabled;
		o.rmempty = false;

		o = s.option(form.Value, 'edge_host', _('99Pi Plus IP address'));
		o.default = '192.168.5.130';
		o.datatype = 'host';
		o.rmempty = false;

		o = s.option(form.Value, 'edge_port', _('99Pi control port'));
		o.default = '8081';
		o.datatype = 'port';

		o = s.option(form.Value, 'edge_stream_port', _('99Pi MJPEG port'));
		o.default = '8080';
		o.datatype = 'port';

		o = s.option(form.Value, 'edge_audio_port', _('99Pi audio port'));
		o.default = '8082';
		o.datatype = 'port';

		o = s.option(form.Value, 'listen_port', _('Hub WebSocket port'));
		o.default = '8081';
		o.datatype = 'port';

		o = s.option(form.Value, 'hub_url', _('Public Hub KVM URL'),
			_('Shown on the locked 99Pi page as a direct redirect button.'));
		o.default = 'http://192.168.5.1/kvm/';

		o = s.option(form.Value, 'secret', _('Shared cascade secret'),
			_('Optional. Must match cascade_secret on 99Pi Plus if set.'));
		o.password = true;

		o = s.option(form.ListValue, 'default_profile', _('Default H.264 profile'));
		o.value('1', '720p30 (QP 28)');
		o.value('2', '1080p20 (QP 26)');
		o.value('3', '1080p30 (QP 22)');
		o.value('4', '720p60 (QP 26)');
		o.value('5', '1080p60 (QP 24)');
		o.default = '2';

		o = s.option(form.Value, 'idle_timeout', _('99Pi video idle timeout (s)'));
		o.default = '30';
		o.datatype = 'range(0,86400)';

		o = s.option(form.Value, 'vaapi_device', _('VAAPI render device'));
		o.default = '/dev/dri/renderD128';

		return m.render();
	}
});
