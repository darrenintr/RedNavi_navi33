// SPDX-License-Identifier: BSD-3-Clause
(function () {
    'use strict';
    function check(ok, message) { if (!ok) throw Error(message); }
    function transport() {
        return {setTransportOptions(options) { return options; }};
    }
    const engine = {
        setKrispPath() { throw Error('native Krisp path opened'); },
        setupKrispPath() { this.setKrispPath('model'); },
        setTransportOptions(options, marker) {
            check(this === engine && marker === 17, 'lost receiver or extra arguments');
            return options;
        },
        createVoiceConnectionWithOptions(id, options, cb) {
            check(this === engine && id === 1, 'wrong voice connection');
            cb(options);
            return transport();
        },
        createReplayConnection(enabled) { return enabled ? transport() : null; },
    };
    function install(target, model, features, arch = 'x64') {
        const module = {exports: target};
        const process = {platform: 'darwin', arch};
        function require(name) {
            if (name === 'os') return {cpus: () => [{model}]};
            if (name === 'child_process') return {execFileSync(file, args) {
                check(file === '/usr/sbin/sysctl', 'unexpected CPU check');
                check(args.join(' ') === '-n machdep.cpu.vendor hw.optional.sse4_1 hw.optional.avx2_0',
                      'incomplete capability query');
                if (!features) throw Error('unavailable');
                return features;
            }};
            throw Error('unknown dependency');
        }
        /* install fallback */
    }
    const intel = 'GenuineIntel\n1\n1\n';
    const original = Object.freeze({...engine, setKrispPath(model) { return model; }});
    install(original, 'Intel(R) Core(TM)', intel);
    check(original.setKrispPath('full_NC') === 'full_NC', 'lost native Krisp path');
    const request = Object.freeze({noiseCancellation: true, vadUseKrisp: true});
    check(original.setTransportOptions.call(engine, request, 17) === request, 'changed native settings');
    for (const args of [
        ['Intel', 'GenuineIntel\n1\n0\n'], ['Intel', 'GenuineIntel\n0\n1\n'],
        ['Intel', 'AuthenticAMD\n1\n1\n'], ['Intel', null], ['Intel', ''],
        ['AMD Ryzen 5 3600', intel], ['Intel', intel, 'arm64'],
    ]) {
        const guarded = {...engine};
        install(guarded, ...args);
        check(guarded.setTransportOptions !== engine.setTransportOptions, 'unsafe passthrough');
        guarded.setupKrispPath();
    }
    install(engine, 'AMD Ryzen 5 3600', 'AuthenticAMD\n1\n1\n');
    engine.setupKrispPath();
    const send = options => engine.setTransportOptions(options, 17);
    const off = { noiseCancellation: false, noiseSuppression: false };
    const standard = { noiseSuppression: true, noiseCancellation: false };
    check(send(off) === off && send(standard) === standard, 'changed ordinary modes');
    const on = Object.freeze({ noiseCancellation: true, noiseSuppression: false,
        noiseCancellationDuringProcessing: true, echoCancellation: true, vadUseKrisp: true });
    const result = send(on);
    check(result.noiseSuppression && !result.noiseCancellation && !result.vadUseKrisp &&
          !result.noiseCancellationDuringProcessing && result.echoCancellation, 'fallback settings');
    const volume = { inputVolume: 73 };
    check(send(volume) === volume, 'unexpected changes to unrelated settings');
    check(send({noiseSuppression: false}).noiseSuppression, 'lost fallback on partial update');
    check(!send({noiseCancellation: false}).noiseSuppression, 'could not turn off');
    send(standard);
    send({noiseCancellation: true});
    check(send({noiseCancellation: false}).noiseSuppression, 'lost standard mode');

    const vad = Object.freeze({ vadUseKrisp: true, vadThreshold: -45 });
    const settings = Object.freeze({ inputModeOptions: vad });
    function checkVAD(options) {
        check(!options.inputModeOptions.vadUseKrisp && options.inputModeOptions.vadThreshold === -45,
              'connection VAD settings');
    }
    check(engine.createOwnStreamConnectionWithOptions === engine.createVoiceConnectionWithOptions,
          'stream alias diverged');
    for (let i = 0; i < 3; i++) {
        const connection = engine.createVoiceConnectionWithOptions(1, settings, checkVAD);
        checkVAD(connection.setTransportOptions(settings));
        check(connection.setTransportOptions(off) === off, 'leaked state from previous connection');
        check(connection.setTransportOptions(on).noiseSuppression, 'reconnect failed');
    }
    check(engine.createReplayConnection(false) === null, 'changed null replay');
    checkVAD(engine.createReplayConnection(true).setTransportOptions(settings));
})();
