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

function getServiceStatus() {
	return Promise.all([
		L.resolveDefault(callServiceList('kvm'), {}),
		L.resolveDefault(callServiceList('kvm-video'), {})
	]).then(function(results) {
		const instances = results[0]?.kvm?.instances || {};
		const videoInstances = results[1]?.['kvm-video']?.instances || {};
		return {
			daemon: instances?.daemon?.running === true,
			streamer: videoInstances?.ustreamer?.running === true,
			audio: instances?.audio?.running === true
		};
	});
}

function statusBadge(label, running) {
	return E('span', {
		'class': 'label-status',
		'style': 'display:inline-block;margin-right:1.5em;color:' +
			(running ? 'green' : 'red')
	}, [ E('strong', {}, [ label + ': ' + (running ? _('RUNNING') : _('NOT RUNNING')) ]) ]);
}

function kvmUrl(port) {
	return window.location.origin + '/kvm/?stream_port=' + encodeURIComponent(port);
}

return view.extend({
	load() {
		return Promise.all([ uci.load('kvm') ]);
	},

	render(data) {
		let m, s, o;
		const streamPort = uci.get(data[0], 'main', 'stream_port') || '8080';

		m = new form.Map('kvm', _('Loongson KVM'),
			_('Configure the 99Pi Plus video stream and CH9329/ESP32 control bridge. Saving and applying changes restarts the service.'));

		s = m.section(form.TypedSection);
		s.anonymous = true;
		s.render = function() {
			const state = E('span', { 'id': 'kvm_service_status' }, [ _('Collecting data…') ]);
			const restart = E('button', {
				'class': 'btn cbi-button cbi-button-action',
				'click': function(ev) {
					ev.preventDefault();
					ev.currentTarget.disabled = true;
					ev.currentTarget.classList.add('spinning');
					return Promise.all([
						callInitAction('kvm', 'restart'),
						callInitAction('kvm-video', 'restart')
					]).then(function() {
						ui.addNotification(null, E('p', {}, [ _('KVM service restarted.') ]));
					}).catch(function(err) {
						ui.addNotification(null, E('p', {}, [ err.message ]), 'error');
					}).finally(function() {
						ev.currentTarget.disabled = false;
						ev.currentTarget.classList.remove('spinning');
					});
				}
			}, [ _('Restart service') ]);

			poll.add(function() {
				return getServiceStatus().then(function(status) {
					dom.content(state, [
						statusBadge(_('Control'), status.daemon),
						statusBadge(_('Video'), status.streamer),
						statusBadge(_('Audio'), status.audio)
					]);
				});
			});

			return E('div', { 'class': 'cbi-section' }, [
				E('p', {}, [ state ]),
				E('p', {}, [
					E('a', {
						'class': 'btn cbi-button cbi-button-apply',
						'href': kvmUrl(streamPort),
						'target': '_blank',
						'rel': 'noreferrer noopener'
					}, [ _('Open KVM') ]),
					' ', restart
				])
			]);
		};

		s = m.section(form.NamedSection, 'main', 'kvm', _('Settings'));
		s.addremove = false;
		s.tab('video', _('Video'));
		s.tab('audio', _('Audio'));
		s.tab('control', _('Keyboard & Mouse'));
		s.tab('power', _('Power'));
		s.tab('network', _('Network'));

		o = s.taboption('video', form.ListValue, 'resolution', _('Resolution'),
			_('720p at 15 FPS is the recommended remote profile; 1080p at 60 FPS is intended for LAN use.'));
		o.value('1280x720', '1280×720');
		o.value('1920x1080', '1920×1080');
		o.default = '1280x720';
		o.rmempty = false;

		o = s.taboption('audio', form.Flag, 'audio_enabled', _('Enable HDMI audio'),
			_('Expose MS2109 HDMI audio to the browser. The capture device remains idle until a listener connects.'));
		o.default = o.enabled;
		o.rmempty = false;

		o = s.taboption('audio', form.Value, 'audio_device', _('Audio capture device'));
		o.default = 'hw:CARD=U0x345f0x2109,DEV=0';
		o.placeholder = 'hw:CARD=U0x345f0x2109,DEV=0';
		o.rmempty = false;
		o.depends('audio_enabled', '1');

		o = s.taboption('audio', form.ListValue, 'audio_rate', _('Sample rate'));
		o.value('44100', '44.1 kHz');
		o.value('48000', '48 kHz');
		o.default = '48000';
		o.rmempty = false;
		o.depends('audio_enabled', '1');

		o = s.taboption('audio', form.ListValue, 'audio_channels', _('Browser channels'),
			_('Mono halves audio bandwidth; stereo preserves the original HDMI channels.'));
		o.value('1', _('Mono (recommended)'));
		o.value('2', _('Stereo'));
		o.default = '1';
		o.rmempty = false;
		o.depends('audio_enabled', '1');

		o = s.taboption('video', form.ListValue, 'fps', _('Frame rate'));
		[ '5', '8', '10', '15', '18', '20', '30', '60' ].forEach(function(fps) {
			o.value(fps, fps + ' FPS');
		});
		o.default = '15';
		o.rmempty = false;

		o = s.taboption('video', form.Value, 'video_device', _('Capture device'));
		o.default = '/dev/video0';
		o.placeholder = '/dev/video0';
		o.rmempty = false;

		o = s.taboption('video', form.Flag, 'slowdown', _('Idle slowdown'),
			_('Reduce capture rate when no stream client is connected.'));
		o.default = o.enabled;
		o.rmempty = false;

		o = s.taboption('video', form.Value, 'drop_same_frames', _('Drop identical frames'),
			_('Skip byte-identical JPEG frames to reduce traffic on static screens. A fresh frame is sent after this many consecutive drops; set to 0 to disable.'));
		o.default = '30';
		o.datatype = 'range(0,60)';
		o.placeholder = '30';
		o.rmempty = false;

		o = s.taboption('video', form.Flag, 'video_idle_stop', _('Sleep video when idle'),
			_('Stop uStreamer after the last KVM client disconnects. Opening the KVM page wakes it automatically; HDMI will appear as hot-plugged.'));
		o.default = o.enabled;
		o.rmempty = false;

		o = s.taboption('video', form.Value, 'video_idle_timeout', _('Video idle timeout'));
		o.default = '300';
		o.datatype = 'range(30,86400)';
		o.rmempty = false;
		o.depends('video_idle_stop', '1');

		o = s.taboption('control', form.ListValue, 'backend', _('Serial HID backend'));
		o.value('ch9329', 'CH9329');
		o.value('esp32', 'ESP32-S3');
		o.default = 'ch9329';
		o.rmempty = false;

		o = s.taboption('control', form.Value, 'serial', _('Serial device'));
		o.default = '/dev/ttyS0';
		o.placeholder = '/dev/ttyS0';
		o.rmempty = false;

		o = s.taboption('control', form.Flag, 'blind', _('Blind serial mode'),
			_('Do not depend on UART replies. Keep enabled for TX-only CH9329 wiring.'));
		o.default = o.enabled;
		o.rmempty = false;

		o = s.taboption('power', form.Flag, 'power_enabled', _('Enable power control'),
			_('Drive a GPIO to simulate the computer power button.'));
		o.default = o.enabled;
		o.rmempty = false;

		o = s.taboption('power', form.Value, 'power_gpio', _('GPIO number'),
			_('Global sysfs GPIO number. GPIO 66 is the tested default on this 99Pi Plus.'));
		o.default = '66';
		o.datatype = 'uinteger';
		o.rmempty = false;
		o.depends('power_enabled', '1');

		o = s.taboption('power', form.Flag, 'power_active_low', _('Active-low output'),
			_('Enable only when the connected relay module is triggered by a low input level.'));
		o.default = o.disabled;
		o.rmempty = false;
		o.depends('power_enabled', '1');

		o = s.taboption('power', form.Value, 'power_short_ms', _('Short press duration'));
		o.default = '400';
		o.datatype = 'range(100,2000)';
		o.rmempty = false;
		o.depends('power_enabled', '1');

		o = s.taboption('power', form.Value, 'power_long_ms', _('Forced-off duration'));
		o.default = '5000';
		o.datatype = 'range(2000,10000)';
		o.rmempty = false;
		o.depends('power_enabled', '1');

		o = s.taboption('network', form.Value, 'stream_host', _('Video listen address'));
		o.default = '0.0.0.0';
		o.datatype = 'ipaddr';
		o.rmempty = false;

		o = s.taboption('network', form.Value, 'stream_port', _('Video and web port'));
		o.default = '8080';
		o.datatype = 'port';
		o.rmempty = false;

		o = s.taboption('network', form.Value, 'websocket_port', _('Control WebSocket port'));
		o.default = '8081';
		o.datatype = 'port';
		o.rmempty = false;

		o = s.taboption('network', form.Value, 'cascade_allow_ip', _('Allowed Cascade Hub IP'),
			_('Optional. Restrict N5105/Hub takeover registration to a specific LAN IP (e.g. 192.168.5.1).'));
		o.datatype = 'ip4addr';
		o.placeholder = '192.168.5.1';

		o = s.taboption('network', form.Value, 'cascade_secret', _('Cascade shared secret'),
			_('Optional. Must match the secret configured on the N5105 KVM Hub if set.'));
		o.password = true;

		return m.render();
	}
});
