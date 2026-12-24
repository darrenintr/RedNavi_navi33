// SPDX-License-Identifier: BSD-3-Clause
// Appended to the verified Discord voice wrapper on affected AMD Macs only.
// The renderer can exit inside MKL, before JS can catch a native error.
;(function useWebRTC(voice) {
    // Keep the native voice engine from opening the model on alternate paths.
    // Other consumers of the Discord SDK and its signed files are untouched.
    voice.setKrispPath = () => {};

    // The engine gets capture settings. Individual connections also get VAD
    // settings, including on reconnect. Preserve sparse updates and remember
    // the requested Standard setting independently of our temporary fallback.
    function translator() {
        let krisp = false;
        let standard = false;
        return function translate(options) {
            if (!options || typeof options !== 'object') return options;
            const wasKrisp = krisp;
            krisp = options.noiseCancellation ?? krisp;
            standard = options.noiseSuppression ?? standard;
            const nestedVAD = options.inputModeOptions?.vadUseKrisp;
            const changeSuppression = (wasKrisp || krisp) &&
                (options.noiseCancellation != null || options.noiseSuppression != null);
            if (!changeSuppression && !options.noiseCancellationDuringProcessing &&
                !options.vadUseKrisp && !nestedVAD) return options;

            const safe = { ...options };
            if (changeSuppression) {
                safe.noiseCancellation = false;
                safe.noiseSuppression = krisp || standard;
            }
            if (options.noiseCancellationDuringProcessing) safe.noiseCancellationDuringProcessing = false;
            if (options.vadUseKrisp) safe.vadUseKrisp = false;
            if (nestedVAD) safe.inputModeOptions = { ...options.inputModeOptions, vadUseKrisp: false };
            return safe;
        };
    }

    function guard(target, translate) {
        const set = target.setTransportOptions;
        target.setTransportOptions = function (options, ...rest) {
            return set.call(this, translate(options), ...rest);
        };
        return target;
    }

    guard(voice, translator());
    const create = voice.createVoiceConnectionWithOptions;
    voice.createVoiceConnectionWithOptions = function (id, options, ...rest) {
        const translate = translator();
        return guard(create.call(this, id, translate(options), ...rest), translate);
    };
    voice.createOwnStreamConnectionWithOptions = voice.createVoiceConnectionWithOptions;
    const replay = voice.createReplayConnection;
    voice.createReplayConnection = function (...args) {
        const connection = replay.apply(this, args);
        return connection && guard(connection, translator());
    };
})(module.exports);
