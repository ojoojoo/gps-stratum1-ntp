"""Generate the certificate the device serves over HTTPS.

    python make_cert.py <ip-or-hostname> [more ...]

Two tiers, on purpose. A small certificate authority is created once and lives
on *this machine*, outside the sketch folder; the device only ever gets a leaf
certificate signed by it. The CA certificate is the one you install as
trusted.

Why not a single self-signed certificate, which is simpler? Because to get a
clean padlock it has to be installed as a trusted root, and a trusted root is
allowed to vouch for any name on the internet. Doing that with a key that
lives in the flash of a gadget on the LAN means anyone who takes the device
over -- through the OTA port, or a bug in the TLS stack -- walks away with a
key that can impersonate any website to every machine that trusts it. A leaf
key can impersonate nothing but this board.

It is also less work over time: the trust anchor never changes, so changing
the device's hostname or address only means reissuing the leaf. Nothing has to
be re-trusted in Windows again.

The CA is additionally name-constrained, so even the CA key cannot vouch for
anything outside the names given here.

Uses EC P-256 rather than RSA: the handshake costs the ESP32 far less CPU and
RAM, which matters on a box whose day job is keeping time.
"""
import os, subprocess, sys, shutil, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
# Deliberately outside the sketch folder, so the CA key is never near the
# repository and is not swept up by a careless `git add`.
CA_DIR = os.path.abspath(os.path.join(HERE, "..", "_ntp-ca"))
CA_KEY = os.path.join(CA_DIR, "ca_key.pem")
CA_CRT = os.path.join(CA_DIR, "ca_cert.pem")
HOST = "ntp-gps-esp32"

if len(sys.argv) < 2:
    sys.exit("usage: python make_cert.py <ip-or-hostname> [more ...]\n"
             "Anything that parses as an address becomes an IP SAN, anything\n"
             "else a DNS SAN. Pass every name you actually browse to: a\n"
             "certificate that does not name the host you typed still fails,\n"
             "trusted or not.\n"
             "  e.g. python make_cert.py 10.0.0.5 ntp.example.lan")


def is_ip(s):
    parts = s.split(".")
    return len(parts) == 4 and all(p.isdigit() and 0 <= int(p) <= 255 for p in parts)


IPS = [a for a in sys.argv[1:] if is_ip(a)]
NAMES = [a for a in sys.argv[1:] if not is_ip(a)]

openssl = shutil.which("openssl") or r"C:\Program Files\Git\ucrt64\bin\openssl.exe"
if not os.path.exists(openssl) and not shutil.which("openssl"):
    sys.exit("openssl not found")

dns = ["DNS:%s" % HOST, "DNS:%s.local" % HOST] + ["DNS:" + n for n in NAMES]
seen = set()
dns = [d for d in dns if not (d in seen or seen.add(d))]
san = ",".join(dns + ["IP:" + i for i in IPS])
CN = NAMES[0] if NAMES else HOST


def run(args):
    p = subprocess.run(args, capture_output=True, text=True)
    if p.returncode != 0:
        sys.exit("openssl failed: %s\n%s" % (" ".join(args[1:3]), p.stderr.strip()))


def ec_key(path):
    run([openssl, "genpkey", "-algorithm", "EC",
         "-pkeyopt", "ec_paramgen_curve:prime256v1", "-out", path])


# ---------------------------------------------------------------------------
# The CA: created once, then reused. Regenerating it would mean re-trusting it
# on every machine, so it is left alone if it already exists.
# ---------------------------------------------------------------------------
if not (os.path.exists(CA_KEY) and os.path.exists(CA_CRT)):
    os.makedirs(CA_DIR, exist_ok=True)
    ec_key(CA_KEY)

    # Permitted subtrees. A name type with no permitted subtree is
    # unconstrained, so DNS and IP must both be listed or the constraint is
    # worth nothing. Hostnames are covered by their parent domain; a bare
    # label such as "ntp-gps-esp32" has no parent, so it is named outright.
    suffixes = sorted({"." + n.split(".", 1)[1] for n in NAMES if "." in n} |
                      {".local"})
    permitted = ["permitted;DNS:" + s for s in suffixes]
    permitted += ["permitted;DNS:%s" % HOST]
    permitted += ["permitted;IP:%s/255.255.255.255" % i for i in IPS]
    # Shut the door on the name types this CA has no business asserting.
    permitted += ["excluded;email:.", "excluded;URI:."]

    # `openssl req` here does not accept -extfile, so the extensions go in as
    # -addext. Each is one argv element; the commas inside a value are fine.
    run([openssl, "req", "-x509", "-new", "-key", CA_KEY, "-out", CA_CRT,
         "-days", "3650", "-sha256",
         "-subj", "/CN=GPS NTP server local CA/O=GPS NTP server",
         "-addext", "basicConstraints=critical,CA:true,pathlen:0",
         "-addext", "keyUsage=critical,keyCertSign,cRLSign",
         "-addext", "subjectKeyIdentifier=hash",
         "-addext", "nameConstraints=critical," + ",".join(permitted)])
    print("created a new CA in", CA_DIR)
    print("  -> install ca_cert.pem as trusted; this is the only file you trust")
else:
    print("reusing the existing CA in", CA_DIR)

# ---------------------------------------------------------------------------
# The leaf: regenerated freely. It can vouch for nothing but itself.
# ---------------------------------------------------------------------------
tmp = tempfile.mkdtemp()
key = os.path.join(tmp, "leaf_key.pem")
csr = os.path.join(tmp, "leaf.csr")
crt = os.path.join(tmp, "leaf_cert.pem")
ext = os.path.join(tmp, "leaf.ext")

ec_key(key)
run([openssl, "req", "-new", "-key", key, "-out", csr,
     "-subj", "/CN=%s/O=GPS NTP server" % CN])

with open(ext, "w", encoding="ascii", newline="\n") as f:
    f.write("basicConstraints=critical,CA:false\n")
    # keyUsage must match what the key can actually do. keyEncipherment is
    # meaningless for an EC key -- ECDSA cannot do key transport -- and
    # mbedTLS rejects such a certificate outright, which looks exactly like
    # "EC is unsupported". It is not: the extension was simply wrong.
    f.write("keyUsage=critical,digitalSignature\n")
    f.write("extendedKeyUsage=serverAuth\n")
    f.write("subjectKeyIdentifier=hash\n")
    f.write("authorityKeyIdentifier=keyid,issuer\n")
    f.write("subjectAltName=%s\n" % san)

run([openssl, "x509", "-req", "-in", csr, "-CA", CA_CRT, "-CAkey", CA_KEY,
     "-CAcreateserial", "-out", crt, "-days", "3650", "-sha256",
     "-extfile", ext])


def emit(path, name):
    body = open(path, "r", encoding="ascii").read().replace("\r\n", "\n")
    lines = "".join('    "%s\\n"\n' % l for l in body.strip().split("\n"))
    return "static const char %s[] PROGMEM =\n%s    ;\n" % (name, lines)


with open(os.path.join(HERE, "cert.h"), "w", encoding="ascii", newline="\n") as f:
    f.write("#pragma once\n\n")
    f.write("// Generated by make_cert.py. Not in version control: holds a private key.\n")
    f.write("// This is a LEAF certificate signed by the CA in %s\n" % CA_DIR)
    f.write("// It cannot sign anything: basicConstraints CA:false.\n")
    f.write("// Subject alt names: %s\n\n" % san)
    f.write(emit(crt, "SERVER_CERT_PEM"))
    f.write("\n")
    f.write(emit(key, "SERVER_KEY_PEM"))

# The CA certificate, copied where it is easy to find. No private key in it.
pub = os.path.join(HERE, "ntp-ca.crt")
with open(pub, "w", encoding="ascii", newline="\n") as f:
    f.write(open(CA_CRT, "r", encoding="ascii").read().replace("\r\n", "\n"))

for p in (key, csr, crt, ext):
    try:
        os.remove(p)
    except OSError:
        pass
os.rmdir(tmp)

print("cert.h written (leaf, CA:false); SAN =", san)
print("trust this file once, and never again:", pub)
