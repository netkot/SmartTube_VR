"""
SmartTube VR release: version bump, signed release build, update manifest, GitHub release.

The app checks https://github.com/netkot/SmartTube_VR/releases/download/latest/smarttube_quest.json
(common/src/ststable/res/values/update_urls.xml) and offers the update when the manifest has a bigger versionCode.

Usage (from the SmartTube folder):
    python -I quest_release.py -c "First change" -c "Second change"      build only
    python -I quest_release.py -c "..." --publish                       build and upload to GitHub
    python -I quest_release.py --publish-only                           upload the last build again

Publishing also commits the version bump and the manifest ("Release <version>"), pushes HEAD to main
and moves the "latest" tag there, so the release source archives match the published build.

Every build keeps only the latest SmartTubeVR_<version>_arm64-v8a.apk in ../build and updates ../build/notes.txt (the mod description): the "Версия:" line and new "° ..." items
(the changelog lines, or -n lines instead; --no-note adds nothing).

Needs: keystore.properties in this folder (release key), JDK 17 in ../jdk17, gh logged in.
The release history lives in quest/smarttube_quest.json (committed with the code).
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
REPO = "netkot/SmartTube_VR"
TAG = "latest"
BRANCH = "main"  # GitHub branch with the code (local branch: quest)
ABI = "arm64-v8a"
APK_ASSET = "SmartTubeVR_%s.apk" % ABI
MANIFEST_ASSET = "smarttube_quest.json"
MANIFEST = os.path.join(ROOT, "quest", MANIFEST_ASSET)
GRADLE = os.path.join(ROOT, "smarttubetv", "build.gradle")
APK_DIR = os.path.join(ROOT, "smarttubetv", "build", "outputs", "apk", "ststable", "release")
OUT_DIR = os.path.join(os.path.dirname(ROOT), "build")
JDK = os.path.join(os.path.dirname(ROOT), "jdk17")
DOWNLOAD_URL = "https://github.com/%s/releases/download/%s/%s" % (REPO, TAG, APK_ASSET)
NOTES = os.path.join(OUT_DIR, "notes.txt")


def read_gradle():
    with open(GRADLE, "rb") as f:
        return f.read().decode("utf-8")


def write_gradle(text):
    with open(GRADLE, "wb") as f:
        f.write(text.encode("utf-8"))


def get_version(text):
    code = int(re.search(r"^\s*versionCode (\d+)", text, re.M).group(1))
    name = re.search(r'^\s*versionName "([^"]+)"', text, re.M).group(1)
    return code, name


def set_version(text, code, name):
    text = re.sub(r"^(\s*versionCode )\d+", r"\g<1>%d" % code, text, count=1, flags=re.M)
    return re.sub(r'^(\s*versionName )"[^"]+"', r'\g<1>"%s"' % name, text, count=1, flags=re.M)


def next_name(name):
    # 32.85-q1 -> 32.85-q2
    m = re.match(r"^(.*-q)(\d+)$", name)
    return "%s%d" % (m.group(1), int(m.group(2)) + 1) if m else name + "-q1"


def load_manifest():
    if os.path.exists(MANIFEST):
        with open(MANIFEST, encoding="utf-8") as f:
            return json.load(f)
    return {}


def save_manifest(manifest):
    os.makedirs(os.path.dirname(MANIFEST), exist_ok=True)
    with open(MANIFEST, "w", encoding="utf-8", newline="\n") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=2)
        f.write("\n")


def run(cmd, **kwargs):
    print(">", " ".join(cmd))
    subprocess.run(cmd, check=True, **kwargs)


def build():
    if not os.path.exists(os.path.join(ROOT, "keystore.properties")):
        sys.exit("keystore.properties not found: the release must be signed with the release key")
    env = dict(os.environ, JAVA_HOME=JDK)
    gradlew = os.path.join(ROOT, "gradlew.bat" if os.name == "nt" else "gradlew")
    run([gradlew, "assembleStstableRelease", "--no-daemon", "-q"], cwd=ROOT, env=env)
    apks = [f for f in os.listdir(APK_DIR) if f.endswith("_%s.apk" % ABI)]
    if len(apks) != 1:
        sys.exit("Expected one %s apk in %s, found: %s" % (ABI, APK_DIR, apks))
    return os.path.join(APK_DIR, apks[0])


def publish(apk, manifest_path):
    asset_dir = os.path.join(OUT_DIR, "release")
    os.makedirs(asset_dir, exist_ok=True)
    asset = os.path.join(asset_dir, APK_ASSET)
    shutil.copyfile(apk, asset)
    if subprocess.run(["gh", "release", "view", TAG, "-R", REPO], capture_output=True).returncode != 0:
        run(["gh", "release", "create", TAG, "-R", REPO, "--title", "SmartTube VR (latest)",
             "--notes", "Latest SmartTube VR build. The app updates itself from this release."])
    run(["gh", "release", "upload", TAG, asset, manifest_path, "-R", REPO, "--clobber"])
    move_tag()


def git(*args, capture=False):
    if capture:
        return subprocess.run(["git"] + list(args), cwd=ROOT, check=True, capture_output=True, text=True).stdout.strip()
    run(["git"] + list(args), cwd=ROOT)


def move_tag():
    """Commit the release files, push the branch and move the release tag to it (the release source archives follow the tag)."""
    release_files = [os.path.relpath(GRADLE, ROOT), os.path.relpath(MANIFEST, ROOT)]
    if git("status", "--porcelain", "--", *release_files, capture=True):
        _, name = get_version(read_gradle())
        git("add", "--", *release_files)
        git("commit", "-m", "Release %s" % name, "--", *release_files)
    other = git("status", "--porcelain", "--untracked-files=no", capture=True)
    if other:
        print("NOTE: uncommitted changes are not in the release tag:\n" + other)
    git("push", "origin", "HEAD:" + BRANCH)
    git("tag", "-f", TAG, "HEAD")
    git("push", "-f", "origin", "refs/tags/" + TAG)


def remove_old_apks(keep):
    """Only the latest build stays in ../build."""
    for f in os.listdir(OUT_DIR):
        path = os.path.join(OUT_DIR, f)
        if f.startswith("SmartTubeVR_") and f.endswith("_%s.apk" % ABI) and os.path.isfile(path)                 and os.path.normcase(path) != os.path.normcase(keep):
            os.remove(path)
            print("Removed old build:", path)


def update_notes(version_name, items):
    """Mod description: new version, new items appended as "° ..." (already listed ones are skipped)."""
    if not os.path.exists(NOTES):
        print("NOTE: %s not found, not updated" % NOTES)
        return
    with open(NOTES, "rb") as f:
        raw = f.read()
    crlf = b"\r\n" in raw
    lines = raw.decode("utf-8").replace("\r\n", "\n").rstrip("\n").split("\n")
    lines = ["Версия: " + version_name if line.startswith("Версия:") else line for line in lines]
    for item in items:
        bullet = "° " + item.rstrip(".") + "."
        if bullet not in lines:
            lines.append(bullet)
    text = "\n".join(lines)
    with open(NOTES, "wb") as f:
        f.write((text.replace("\n", "\r\n") if crlf else text).encode("utf-8"))
    print("Notes:", NOTES)


def main():
    parser = argparse.ArgumentParser(description="SmartTube VR release")
    parser.add_argument("-c", "--changelog", action="append", default=[], help="changelog line (repeat)")
    parser.add_argument("-n", "--note", action="append", default=[], help="notes.txt item instead of the changelog (repeat)")
    parser.add_argument("--no-note", action="store_true", help="only update the version in notes.txt")
    parser.add_argument("--version-name", help="version name, default: next -qN")
    parser.add_argument("--publish", action="store_true", help="upload the apk and manifest to GitHub")
    parser.add_argument("--publish-only", action="store_true", help="upload the last build without building")
    args = parser.parse_args()

    if args.publish_only:
        apks = [os.path.join(APK_DIR, f) for f in os.listdir(APK_DIR) if f.endswith("_%s.apk" % ABI)]
        publish(apks[0], MANIFEST)
        return

    if not args.changelog:
        sys.exit("Give at least one changelog line: -c \"...\"")

    manifest = load_manifest()
    text = read_gradle()
    code, name = get_version(text)
    released = {v.get("versionCode") for k, v in manifest.items() if k != "package"}
    if code in released:  # this version is already out: next one
        code, name = code + 1, next_name(name)
    if args.version_name:
        name = args.version_name
    write_gradle(set_version(text, code, name))
    print("Version: %s (%d)" % (name, code))

    apk = build()

    manifest["package"] = {"downloadUrl": DOWNLOAD_URL, "downloadUrlList": [DOWNLOAD_URL],
                           "downloadUrlList_" + ABI: [DOWNLOAD_URL]}
    manifest[name] = {"versionCode": code, "changelog": args.changelog, "changelog_ru": args.changelog}
    save_manifest(manifest)

    os.makedirs(OUT_DIR, exist_ok=True)
    local_apk = os.path.join(OUT_DIR, "SmartTubeVR_%s_%s.apk" % (name, ABI))
    shutil.copyfile(apk, local_apk)
    print("APK:", local_apk)
    remove_old_apks(local_apk)
    print("Manifest:", MANIFEST)
    update_notes(name, [] if args.no_note else (args.note or args.changelog))

    if args.publish:
        publish(apk, MANIFEST)


if __name__ == "__main__":
    main()
