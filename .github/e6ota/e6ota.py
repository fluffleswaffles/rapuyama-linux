#!/usr/bin/env python3
# e6ota server side. keygen, release (check a release's assets), publish (by hand), github-sign
# (in github actions), mirror (cron on the server: newest signed -e6 release from github -> www), verify, prune
import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import urllib.error
import urllib.request
import zlib
from pathlib import Path

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

NAMES = ("Image", "e6.dtb")
# format 2 (manifest.2) only, always the pair: e6bfix in C:\sys\bin
BOOT = ("e6bfix.exe", "e6bfix.ldd")
# e6boot (e6cfw-5) runs it as "headless hold", an older one would break the menu's linux
HOLD = b"hold: holding"
SIS_EXE = "\\sys\\bin\\e6bfix_0xe1000024.exe"
SIS_LDD = "\\sys\\bin\\e6bfix.ldd"
MAX_MANIFEST = 4096
API = "https://api.github.com"


def sha512_file(path):
	h = hashlib.sha512()
	with open(path, "rb") as f:
		for block in iter(lambda: f.read(1 << 20), b""):
			h.update(block)
	return h.hexdigest()


def sis_fields(b, kind=None):
	at = 0
	while at + 8 <= len(b):
		if kind is None:
			k, n = struct.unpack_from("<II", b, at)
			at += 8
		else:
			k, n = kind, struct.unpack_from("<I", b, at)[0]
			at += 4
		if n & 0x80000000:
			n = (n & 0x7fffffff) | struct.unpack_from("<I", b, at)[0] << 31
			at += 4
		yield k, b[at:at + n]
		at += (n + 3) & ~3


def sis_field(b, kind):
	for k, d in sis_fields(b):
		if k == kind:
			return d
	raise ValueError("no field %d" % kind)


def sis_array(b):
	return [d for _, d in sis_fields(b[4:], struct.unpack_from("<I", b)[0])]


def sis_data(b):
	algo, size = struct.unpack_from("<IQ", b)
	data = zlib.decompress(b[12:]) if algo == 1 else b[12:]
	if algo not in (0, 1) or len(data) != size:
		raise ValueError("bad compressed field")
	return data


def sis_files(path):
	b = Path(path).read_bytes()
	try:
		if struct.unpack_from("<I", b)[0] != 0x10201a7a:
			raise ValueError("not a sis")
		contents = sis_field(b[16:], 12)
		ctl = sis_field(sis_data(sis_field(contents, 3)), 13)
		unit = sis_array(sis_field(sis_field(contents, 30), 2))[0]
		blobs = [sis_data(sis_field(d, 3)) for d in sis_array(sis_field(unit, 2))]
		files = {}
		for desc in sis_array(sis_field(sis_field(ctl, 28), 2)):
			target = next(sis_fields(desc))[1].decode("utf-16-le")
			files[target[2:].lower()] = blobs[struct.unpack("<I", desc[-4:])[0]]
		return files
	except (ValueError, IndexError, StopIteration, struct.error, zlib.error) as e:
		raise SystemExit("%s: %s" % (path, e))


def bfix_problem(exe):
	if HOLD not in exe:
		return "e6bfix without hold mode (older than e6cfw-5's), it would break the boot menu"
	return None


def bfix_from_sis(path, dest):
	files = sis_files(path)
	if SIS_EXE not in files or SIS_LDD not in files:
		raise SystemExit("%s has no e6bfix exe + ldd" % path)
	why = bfix_problem(files[SIS_EXE])
	if why:
		print("%s: %s, leaving e6bfix out" % (path, why))
		return []
	dest = Path(dest)
	(dest / BOOT[0]).write_bytes(files[SIS_EXE])
	(dest / BOOT[1]).write_bytes(files[SIS_LDD])
	return [dest / n for n in BOOT]


def c_key(pub):
	return "const unsigned char e6ota_pubkey[32] = {%s};\n" % ", ".join("0x%02x" % b for b in pub)


def keygen(a):
	d = Path(a.keydir)
	d.mkdir(parents=True, exist_ok=True)
	if (d / "e6ota.key").exists():
		raise SystemExit("%s exists, not overwriting a signing key" % (d / "e6ota.key"))
	k = Ed25519PrivateKey.generate()
	raw = k.private_bytes(serialization.Encoding.Raw, serialization.PrivateFormat.Raw, serialization.NoEncryption())
	pub = k.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
	fd = os.open(d / "e6ota.key", os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
	with os.fdopen(fd, "w") as f:
		f.write(raw.hex() + "\n")
	(d / "e6ota.pub").write_text(pub.hex() + "\n")
	(d / "e6ota_key.c").write_text(c_key(pub))
	print("%s: e6ota.key (private), e6ota.pub, e6ota_key.c" % d)


def key_from(hexkey):
	return Ed25519PrivateKey.from_private_bytes(bytes.fromhex(hexkey.strip()))


def load_pub(path):
	return Ed25519PublicKey.from_public_bytes(bytes.fromhex(Path(path).read_text().strip()))


def manifest_text(serial, version, files, key, source=None, cfw=None, fmt=1):
	if not re.fullmatch(r"[ -~]{1,63}", version):
		raise SystemExit("version: 1..63 printable ascii characters")
	lines = ["e6ota %d" % fmt, "serial %d" % serial, "version %s" % version]
	lines += ["file %s %d %s %s" % f for f in files]
	if source:
		lines.append("source %s" % source)
	if cfw:
		lines.append("cfw %d %s" % cfw)
	body = ("\n".join(lines) + "\n").encode("ascii")
	text = body + b"sig " + key.sign(body).hex().encode() + b"\n"
	if len(text) > MAX_MANIFEST:
		raise SystemExit("manifest too long")
	parse(text, key.public_key())
	return text


# the clients' rules (ota/c/e6ota.c is the reference)
def parse(text, pub):
	if len(text) > MAX_MANIFEST or not text.endswith(b"\n"):
		raise ValueError("format")
	body, sig = text[:-(4 + 128 + 1)], text[-(4 + 128 + 1):]
	if not sig.startswith(b"sig ") or not body.endswith(b"\n"):
		raise ValueError("format")
	try:
		pub.verify(bytes.fromhex(sig[4:-1].decode()), body)
	except InvalidSignature:
		raise SystemExit("the manifest's signature doesn't verify")
	lines = body.decode("ascii").split("\n")[:-1]
	if lines[0] not in ("e6ota 1", "e6ota 2"):
		raise ValueError("format")
	m = {"files": [], "format": int(lines[0][6:])}
	names = NAMES + (BOOT if m["format"] == 2 else ())
	for l in lines[1:]:
		k, _, rest = l.partition(" ")
		if k in m:
			raise ValueError("%s twice" % k)
		if k == "serial":
			m["serial"] = int(rest)
		elif k in ("version", "source"):
			m[k] = rest
		elif k == "cfw":
			n, url = rest.split(" ")
			m["cfw"] = (int(n), url)
		elif k == "file":
			name, size, sha, path = rest.split(" ")
			if name not in names or any(f["name"] == name for f in m["files"]):
				raise ValueError("name %s" % name)
			m["files"].append({"name": name, "size": int(size), "sha512": sha, "path": path})
		else:
			raise ValueError("line %r" % l)
	if sum(f["name"] in BOOT for f in m["files"]) == 1:
		raise ValueError("e6bfix.exe and e6bfix.ldd come together")
	return m


# manifest for the clients before e6cfw-5, manifest.2 (adds the boot files) for the others
def manifests(serial, version, files, key, source=None, cfw=None):
	old = [f for f in files if f[0] in NAMES]
	return {"manifest": manifest_text(serial, version, old, key, source, cfw),
		"manifest.2": manifest_text(serial, version, files, key, source, cfw, 2)}


def current(www):
	p = Path(www) / "manifest"
	if not p.exists():
		return 0
	m = re.search(rb"^serial (\d+)$", p.read_bytes(), re.M)
	return int(m.group(1)) if m else 0


def install(www, serial, texts, files):
	www = Path(www)
	tmp = www / (".%d.tmp" % serial)
	shutil.rmtree(tmp, ignore_errors=True)
	tmp.mkdir(parents=True)
	for name, src in files.items():
		shutil.copyfile(src, tmp / name)
		os.chmod(tmp / name, 0o644)
	if (www / str(serial)).exists():
		shutil.rmtree(www / str(serial))
	os.rename(tmp, www / str(serial))
	# a stale manifest.2 would hide a newer manifest from the new clients
	if "manifest.2" not in texts and (www / "manifest.2").exists():
		os.unlink(www / "manifest.2")
	for name in ("manifest.2", "manifest"):
		if name not in texts:
			continue
		fd, t = tempfile.mkstemp(dir=www, prefix=".manifest")
		with os.fdopen(fd, "wb") as f:
			f.write(texts[name])
		os.chmod(t, 0o644)
		os.replace(t, www / name)


def publish(a):
	www = Path(a.www)
	www.mkdir(parents=True, exist_ok=True)
	key = key_from(Path(a.key).read_text())
	srcs = {"Image": Path(a.image), "e6.dtb": Path(a.dtb)}
	if a.bfix:
		why = bfix_problem(Path(a.bfix[0]).read_bytes())
		if why:
			raise SystemExit("%s: %s" % (a.bfix[0], why))
		srcs.update(zip(BOOT, map(Path, a.bfix)))
	t = tempfile.TemporaryDirectory()
	if a.sis and not a.bfix:
		srcs.update(zip(BOOT, bfix_from_sis(a.sis, t.name)))
	today = int(datetime.date.today().strftime("%Y%m%d")) * 100
	serial = a.serial or max(today, current(www) + 1)
	if serial <= current(www):
		raise SystemExit("serial %d isn't newer than the published %d" % (serial, current(www)))
	files = [(n, srcs[n].stat().st_size, sha512_file(srcs[n]), "%d/%s" % (serial, n)) for n in srcs]
	cfw = (a.cfw, a.cfw_url) if a.cfw else None
	install(www, serial, manifests(serial, a.version, files, key, a.source, cfw), srcs)
	t.cleanup()
	print("published %d (%s)%s" % (serial, a.version, ", with e6bfix" if BOOT[0] in srcs else ""))


def kind(path):
	b = Path(path).read_bytes()
	if b[:4] == b"\xd0\x0d\xfe\xed":
		return "e6.dtb"
	if b[:4] == b"\x7a\x1a\x20\x10":
		return "e6bfix.sis"
	if len(b) > 0x28 and struct.unpack_from("<I", b, 0x24)[0] == 0x016f2818:
		raise SystemExit("%s is a zImage, e6bfix boots the uncompressed Image" % path)
	if b"Linux version " in b:
		return "Image"
	return None


def release(a):
	got = {}
	for f in a.files:
		n = kind(f)
		if not n:
			raise SystemExit("%s: not a kernel Image, dtb or sis" % f)
		if n in got:
			raise SystemExit("two %s: %s and %s" % (n, got[n], f))
		got[n] = f
	for n in ("Image", "e6.dtb", "e6bfix.sis"):
		if n not in got:
			raise SystemExit("no %s given" % n)
	out = Path(a.out)
	out.mkdir(parents=True, exist_ok=True)
	with tempfile.TemporaryDirectory() as t:
		boot = bfix_from_sis(got["e6bfix.sis"], t)
	for n, f in got.items():
		shutil.copyfile(f, out / n)
		print("%-10s %9d  %s" % (n, (out / n).stat().st_size, f))
	print()
	print("make a release with a tag ending in -e6 and attach the three files in %s." % out)
	print("the workflow signs it for e6ota: Image, e6.dtb%s." % (" and e6bfix (from the sis)" if boot else
		", no e6bfix (see above)"))


def get(url, token=None, accept=None):
	req = urllib.request.Request(url, headers={"User-Agent": "e6ota"})
	if token:
		req.add_header("Authorization", "Bearer " + token)
	if accept:
		req.add_header("Accept", accept)
	return urllib.request.urlopen(req, timeout=120)


def api(path, token=None):
	with get(API + path, token, "application/vnd.github+json") as r:
		return json.load(r)


def fetch_asset(asset, dest, token=None):
	h = hashlib.sha256()
	with get(asset["browser_download_url"], token) as r, open(dest, "wb") as f:
		for block in iter(lambda: r.read(1 << 20), b""):
			h.update(block)
			f.write(block)
	digest = asset.get("digest") or ""
	if digest.startswith("sha256:") and digest[7:] != h.hexdigest():
		raise SystemExit("%s doesn't match github's digest" % asset["name"])
	if os.path.getsize(dest) != asset["size"]:
		raise SystemExit("%s: size" % asset["name"])


def github_sign(a):
	token = os.environ.get("GITHUB_TOKEN")
	key = key_from(os.environ["E6OTA_KEY"])
	rel = api("/repos/%s/releases/tags/%s" % (a.repo, a.tag), token)
	assets = {x["name"]: x for x in rel["assets"]}
	serial = int(re.sub(r"\D", "", rel["published_at"]))
	files = []
	boot = [n for n in BOOT if n in assets]
	if len(boot) == 1:
		raise SystemExit("%s has only %s of the e6bfix pair" % (a.tag, boot[0]))
	with tempfile.TemporaryDirectory() as t:
		for n in NAMES + tuple(boot):
			if n not in assets:
				raise SystemExit("%s has no %s" % (a.tag, n))
			fetch_asset(assets[n], Path(t) / n, token)
		if boot:
			why = bfix_problem((Path(t) / BOOT[0]).read_bytes())
			if why:
				raise SystemExit("%s: %s" % (BOOT[0], why))
		elif "e6bfix.sis" in assets:
			fetch_asset(assets["e6bfix.sis"], Path(t) / "e6bfix.sis", token)
			for f in bfix_from_sis(Path(t) / "e6bfix.sis", t):
				shutil.copyfile(f, f.name)
				boot.append(f.name)
		for n in NAMES + tuple(boot):
			files.append((n, (Path(t) / n).stat().st_size, sha512_file(Path(t) / n), "%d/%s" % (serial, n)))
	cfw = None
	if a.cfw_repo:
		try:
			c = api("/repos/%s/releases/latest" % a.cfw_repo, token)
			n = re.search(r"(\d+)$", c["tag_name"])
			cfw = (int(n.group(1)), c["html_url"]) if n else None
		except Exception as e:
			print("no cfw release: %s" % e)
	texts = manifests(serial, rel["tag_name"][:63], files, key, rel["html_url"], cfw)
	Path(a.out).write_bytes(texts["manifest"])
	Path(a.out + ".2").write_bytes(texts["manifest.2"])
	print(texts["manifest.2"].decode())


def mirror(a):
	token = os.environ.get("GITHUB_TOKEN")
	pub = load_pub(a.pub)
	www = Path(a.www)
	www.mkdir(parents=True, exist_ok=True)
	rels = api("/repos/%s/releases?per_page=30" % a.repo, token)
	rels = [r for r in rels if not r["draft"] and not r["prerelease"] and r["tag_name"].endswith(a.suffix)
		and any(x["name"] == "e6ota-manifest" for x in r["assets"])]
	if not rels:
		print("no signed %s release" % a.suffix)
		return
	rel = max(rels, key=lambda r: r["published_at"])
	assets = {x["name"]: x for x in rel["assets"]}
	with tempfile.TemporaryDirectory() as t:
		texts = {}
		for asset, name in (("e6ota-manifest", "manifest"), ("e6ota-manifest.2", "manifest.2")):
			if asset in assets:
				fetch_asset(assets[asset], Path(t) / name, token)
				texts[name] = (Path(t) / name).read_bytes()
		m = parse(texts["manifest"], pub)
		if "manifest.2" in texts:
			m2 = parse(texts["manifest.2"], pub)
			if m2["format"] != 2 or m2["serial"] != m["serial"] or \
					[f for f in m2["files"] if f["name"] in NAMES] != m["files"]:
				raise SystemExit("manifest.2 doesn't go with manifest")
			m = m2
		if m["serial"] <= current(www):
			print("up to date: %s (%d)" % (rel["tag_name"], current(www)))
			return
		files = {}
		for f in m["files"]:
			p = Path(t) / f["name"]
			fetch_asset(assets[f["name"]], p, token)
			if p.stat().st_size != f["size"] or sha512_file(p) != f["sha512"]:
				raise SystemExit("%s doesn't match the signed manifest" % f["name"])
			if f["path"] != "%d/%s" % (m["serial"], f["name"]):
				raise SystemExit("unexpected path %s" % f["path"])
			files[f["name"]] = p
		install(www, m["serial"], texts, files)
	print("mirrored %s (%d)" % (rel["tag_name"], m["serial"]))
	prune(argparse.Namespace(www=www, keep=a.keep))


def fetch(src, rel):
	if re.match(r"https?://", src):
		with get(src.rstrip("/") + "/" + rel) as r:
			return r.read()
	return (Path(src) / rel).read_bytes()


def verify(a):
	pub = load_pub(a.pub)
	m = parse(fetch(a.src, "manifest"), pub)
	print("serial %d, %s%s" % (m["serial"], m["version"], ", from " + m["source"] if "source" in m else ""))
	try:
		m2 = parse(fetch(a.src, "manifest.2"), pub)
	except (FileNotFoundError, urllib.error.HTTPError):
		m2 = None
		print("  no manifest.2: the e6cfw-5+ clients use manifest")
	if m2:
		if m2["serial"] != m["serial"] or [f for f in m2["files"] if f["name"] in NAMES] != m["files"]:
			raise SystemExit("manifest.2 doesn't go with manifest")
		m = m2
	for f in m["files"]:
		data = fetch(a.src, f["path"])
		ok = len(data) == f["size"] and hashlib.sha512(data).hexdigest() == f["sha512"]
		print("  %-10s %9d %s" % (f["name"], f["size"], "ok" if ok else "MISMATCH"))
		if not ok:
			raise SystemExit(1)


def prune(a):
	www = Path(a.www)
	cur = current(www)
	for s in sorted((int(p.name) for p in www.iterdir() if p.is_dir() and p.name.isdigit()), reverse=True)[a.keep:]:
		if s != cur:
			shutil.rmtree(www / str(s))
			print("removed %d" % s)


def main():
	ap = argparse.ArgumentParser()
	sub = ap.add_subparsers(dest="cmd", required=True)
	p = sub.add_parser("keygen"); p.add_argument("keydir"); p.set_defaults(fn=keygen)
	p = sub.add_parser("release", help="check Image, e6.dtb and e6bfix.sis and put them in OUT for a github release")
	p.add_argument("out"); p.add_argument("files", nargs="+"); p.set_defaults(fn=release)
	p = sub.add_parser("publish")
	p.add_argument("--key", required=True); p.add_argument("--version", required=True)
	p.add_argument("--serial", type=int); p.add_argument("--source")
	p.add_argument("--cfw", type=int); p.add_argument("--cfw-url")
	p.add_argument("--bfix", nargs=2, metavar=("EXE", "LDD"), help="e6bfix_0xe1000024.exe and e6bfix.ldd")
	p.add_argument("--sis", help="or take them out of e6bfix.sis")
	p.add_argument("www"); p.add_argument("image"); p.add_argument("dtb")
	p.set_defaults(fn=publish)
	p = sub.add_parser("github-sign")
	p.add_argument("--repo", required=True); p.add_argument("--tag", required=True)
	p.add_argument("--cfw-repo"); p.add_argument("--out", default="e6ota-manifest")
	p.set_defaults(fn=github_sign)
	p = sub.add_parser("mirror")
	p.add_argument("--repo", required=True); p.add_argument("--pub", required=True)
	p.add_argument("--suffix", default="-e6"); p.add_argument("--keep", type=int, default=3)
	p.add_argument("www"); p.set_defaults(fn=mirror)
	p = sub.add_parser("verify"); p.add_argument("--pub", required=True); p.add_argument("src")
	p.set_defaults(fn=verify)
	p = sub.add_parser("prune"); p.add_argument("www"); p.add_argument("--keep", type=int, default=3)
	p.set_defaults(fn=prune)
	a = ap.parse_args()
	a.fn(a)


if __name__ == "__main__":
	main()
