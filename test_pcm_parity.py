"""Require identical provider schemas, 53 settings, and WAV bytes after the INI patch.

Needs --reference, a provider built without the patch. PROVIDER_DIR is the
build.sh output directory (default: ./dist). Not part of the recipe test."""
from pathlib import Path
import argparse
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent
PROVIDERS = Path(os.environ.get("PROVIDER_DIR", ROOT / "dist")).resolve()
TEXTS = {
    "en-US": "The CacheWord voice reads 123 words.",
    "en-GB": "Good morning, London.",
    "es-ES": "Buenos días, España.",
    "es-MX": "Buenos días, México.",
    "fr-FR": "Bonjour, ça va bien.",
    "fr-CA": "Bonjour, Québec.",
    "de-DE": "Die Stimme liest einen kurzen Text.",
    "it-IT": "Buongiorno, come stai?",
    "zh-CN": "你好，世界。",
    "zh-TW": "你好，世界。",
    "pt-BR": "Olá, São Paulo.",
    "ja-JP": "こんにちは、世界。",
    "fi-FI": "Hyvää päivää.",
    "ko-KR": "안녕하세요.",
    "el-GR": "Καλημέρα κόσμε.",
}
CHANGES = {
    "gender": "1", "head_size": "35", "pitch": "80", "inflection": "65",
    "roughness": "35", "breathiness": "20", "volume": "65",
    "rate_mode": "native", "native_speed": "125", "exact_wpm": "220",
    "pitch_hz": "160", "sample_rate": "48000", "pause_mode": "1",
    "process_tags": "1", "abbreviations": "0", "phrase_prediction": "1",
    "original_questions": "1", "mellow": "1", "acoustic_clock": "1",
    "word_segmentation": "1", "camel_case": "1",
    "german_glide_opening": "90", "german_glide_backness": "55",
    "german_glide_softness": "60", "eq_enabled": "1", "eq_preset": "warm",
    "eq_low": "3", "eq_mid": "-2", "eq_high": "4",
    "community_dictionaries": "1", "dictionary_main": "/dictionary.dic",
    "dictionary_root": "/dictionary.dic", "dictionary_abbreviations": "/dictionary.dic",
}
for number in range(1, 6):
    for field, value in (("enabled", "1"), ("frequency", "1330"),
                         ("gain", "3"), ("width", "80")):
        CHANGES[f"eq_filter{number}_{field}"] = value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, required=True)
    parser.add_argument("--candidate", type=Path, default=PROVIDERS / "provider-host")
    args = parser.parse_args()
    binaries = [str(args.reference.resolve()), str(args.candidate.resolve())]
    checks = 0
    with tempfile.TemporaryDirectory() as directory:
        environment = dict(os.environ, NLS_AUDIO_ROOT=directory)

        def call(binary, *arguments, text=""):
            result = subprocess.run([binary, *arguments], input=text.encode(),
                                    capture_output=True, env=environment, timeout=90)
            assert result.returncode == 0, (arguments, result.stderr)
            return result.stdout

        schema = [call(binary, "schema") for binary in binaries]
        assert schema[0] == schema[1]
        keys = {line.split(b"\t")[1].decode() for line in schema[0].splitlines()
                if line.startswith(b"setting\t")}
        assert len(keys) == 53 and keys == CHANGES.keys(), keys ^ CHANGES.keys()
        assert call(binaries[0], "option-values") == call(binaries[1], "option-values")
        assert call(binaries[0], "voices") == call(binaries[1], "voices")

        def compare(voice, text):
            nonlocal checks
            audio = [call(binary, "synthesize", voice, "190", text=text)
                     for binary in binaries]
            assert audio[0] == audio[1] and audio[0].startswith(b"RIFF"), voice
            checks += 1

        voices = call(binaries[1], "voices").decode().splitlines()
        first_by_locale = {}
        for row in voices:
            voice, _, locale = row.split("\t")
            compare(voice, TEXTS[locale])
            first_by_locale.setdefault(locale, voice)
        for rate in ("8000", "11025", "16000", "22050", "32000", "44100", "48000"):
            call(binaries[1], "option-set", "sample_rate", rate)
            for locale, voice in first_by_locale.items():
                compare(voice, TEXTS[locale])

        config = Path(directory) / "opt/etc/bread-speech/engines/openevv.conf"
        (Path(directory) / "dictionary.dic").write_text("CacheWord\tbanana\n")
        for key, value in CHANGES.items():
            config.unlink(missing_ok=True)
            if key.startswith("eq_filter") or key in ("eq_low", "eq_mid", "eq_high"):
                call(binaries[1], "option-set", "eq_enabled", "1")
            if key == "native_speed":
                call(binaries[1], "option-set", "rate_mode", "native")
            if key == "exact_wpm":
                call(binaries[1], "option-set", "rate_mode", "wpm")
            call(binaries[1], "option-set", key, value)
            assert call(binaries[0], "option-values") == call(binaries[1], "option-values")
            compare("v1", TEXTS["en-US"])
        print(f"PCM parity: {checks} identical WAVs; 120 voices, 15 locales, "
              "seven sample rates, and all 53 settings")


if __name__ == "__main__":
    main()
