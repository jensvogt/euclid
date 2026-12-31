# euclid

![Release](https://img.shields.io/github/v/release/jensvogt/euclid)
![Downloads](https://img.shields.io/github/downloads/jensvogt/euclid/total)
![License](https://img.shields.io/github/license/jensvogt/euclid)
![Language](https://img.shields.io/github/languages/top/jensvogt/euclid)
![CI](https://img.shields.io/github/actions/workflow/status/jensvogt/euclid/test.yml)

> The services an application usually needs a cloud for - queues, topics, object storage, a
> key/value store, secrets, identity, an API gateway - on one machine, as one supervised process
> tree. Written in modern C++, with no database required.

---

## What is this?

Most applications need a handful of the same things: somewhere to put a file, a queue to hand work
to, a place to keep a password, something to check who is calling, and something to publish an HTTP
endpoint. Assembling that yourself means running MinIO, RabbitMQ, Vault, Keycloak and nginx, and
keeping five sets of concepts, credentials and configuration in your head.

Euclid is those things as one thing. A single gateway process authenticates every request and routes
it over a Unix socket to the module that owns that service; the modules are separate processes it
starts, supervises and restarts. It will also run **your** applications the same way - Java, Python,
Node.js, Rust or C++ - scale them, hand them their credentials, and publish them through its own API
gateway.

It is small enough to run on a laptop, a build agent or an industrial PC, and self-contained enough
to run somewhere with no internet at all.

Euclid speaks its own API, with its own CLI and its own Java, Python, Node.js, Rust and C++ clients.
What it borrows from the large providers is the *shape* of the services and the way resources are
named, because those ideas are good and widely understood.

| Module  | What it does                                                                                    | Familiar as      | Status |
|---------|-------------------------------------------------------------------------------------------------|------------------|--------|
| **eam** | Users, user groups, accounts, namespaces, JWT login sessions and access keys                    | IAM              | ✅     |
| **eqs** | Queues: delayed and dead-letter delivery, priority-weighted receive, long polling               | SQS              | ✅     |
| **ens** | Notifications: publish/subscribe topics fanning out to queues                                   | SNS              | ✅     |
| **esm** | Storage: buckets and objects, multipart transfer, encryption at rest                            | S3               | ✅     |
| **ekv** | Key/value store: tables of JSON items, looked up by key and queried by sort-key range           | DynamoDB         | ✅     |
| **eds** | Domain name service: DNS zones and records, plus names for every application and node           | Route 53         | ✅     |
| **ess** | Secrets store: passwords and connection details, encrypted under an EKM key                     | Secrets Manager  | ✅     |
| **ekm** | Key management: cryptographic keys, encrypt/decrypt, TLS certificates                           | KMS              | ✅     |
| **eap** | Applications: Java, Python, Node.js, Rust or C++ processes euclid runs, scales and supervises   | ECS / App Runner | ✅     |
| **eag** | API gateway: publishes paths to the outside world and proxies them to EAP application instances | API Gateway      | ✅     |
| **ets** | Transfer servers: FTP and SFTP endpoints onto ESM buckets                                       | Transfer Family  | ✅     |
| **ees** | Events: subscribe to what the other modules publish                                             | EventBridge      | ✅     |
| **emo** | Monitoring: metric collection, rollup and retention behind the other modules                    | CloudWatch       | ✅     |
| **emm** | Module management: start, stop, restart, instance and thread limits, export/import              | -                | ✅     |

Everything is driven through `euclid-cli`, a single client binary with one subcommand set per module
(`euclid-cli eqs ...`, `euclid-cli eam ...`), through the desktop UI, or from a program through the
Java, Python, Node.js or C++ client libraries - see [Client libraries](#client-libraries).

---

## Quick start

Nothing to install and nothing to configure. The image runs on an in-memory store held by its own
EMD module, so there is no database to set up and nothing is left behind when the container goes:

```bash
docker run --name euclid -p 5566:5566 -p 2121:2121 -p 8080:8080 jensvogt/euclid:latest
```

The CLI ships inside the image. The gateway serves HTTPS with a self-signed certificate the manager
generates for the container on its first start, so point the client at it once and give the rest of
the session a short name:

```bash
alias ec='docker exec -i euclid euclid-cli --ca-cert /usr/local/euclid/etc/euclid_cert.crt'

# The first run bootstraps an administrator (userId: admin, password: admin) -
# change it immediately in anything but a throwaway.
ec eam login --user admin --password admin

ec eqs create-queue --name my-queue
ec eqs send-message --queue my-queue --body "hello" --priority HIGH
ec eqs receive-messages --queue my-queue --maxCount 10

# A secret is encrypted under an EKM key on the way in; --value-stdin keeps it
# out of the process list and the shell history.
openssl rand -base64 24 | ec ess create-secret --name db-password --value-stdin
ec ess get-secret --name db-password --raw
```

That is the whole of it. `docker rm -f euclid` and nothing remains.

### With workers, in docker-compose

The manager image runs no applications itself: every application runs on a worker. Workers have an
image of their own, `jensvogt/euclid-wrk`, from the same release, with Java 21, Python and Node.js
for the applications it runs:

```yaml
services:
  euclid:
    image: jensvogt/euclid:latest
    hostname: euclid            # the generated gateway certificate is issued to the host name
    ports: [ "5566:5566", "2121:2121", "8080:8080" ]

  wrk-1:
    image: jensvogt/euclid-wrk:latest
    depends_on: [ euclid ]
    restart: unless-stopped
    environment:
      EUCLID_ENDPOINT: https://euclid:5566
      EUCLID_NODE: wrk-1
      EUCLID_NAMESPACE: dev      # only this namespace's applications; leave out for all of them
      EUCLID_LABELS: zone=a      # comma separated, optional
      EUCLID_CA_CERT: /certs/euclid_cert.crt
      # This node's principal's access key - see below. Or leave these out and log in from inside the
      # container instead: docker compose exec wrk-1 euclid-cli ... eam login ...
      EUCLID_ACCESS_KEY_ID: ${WRK1_ACCESS_KEY_ID}
      EUCLID_SECRET_ACCESS_KEY: ${WRK1_SECRET_ACCESS_KEY}
      EUCLID_USER_ID: wrk-1
      EUCLID_ACCOUNT_ID: "<account>"
    volumes:
      - ./certs:/certs:ro
```

Once the manager is up, take its certificate for the workers to trust, and make each worker a
principal holding the built-in `node` role (see [the worker on its own](#the-worker-on-its-own)):

```bash
mkdir -p certs && docker compose cp euclid:/usr/local/euclid/etc/euclid_cert.crt certs/

alias ec='docker compose exec -T euclid euclid-cli --ca-cert /usr/local/euclid/etc/euclid_cert.crt'
ec eam login --user admin --password admin
ec eam register --user wrk-1 --email wrk-1@example.invalid --password <secret> \
    --region eu-central-1 --account-id <account>
ec eam grant-role --role node --principal ern:eam:eu-central-1:<account>:user:wrk-1

# Its access key: logging in as wrk-1 creates one and writes it to the credentials file.
docker compose exec -T wrk-1 euclid-cli --endpoint https://euclid:5566 \
    --ca-cert /certs/euclid_cert.crt eam login --user wrk-1 --password <secret>
docker compose exec -T wrk-1 cat /usr/local/euclid-wrk/.euclid/credentials
```

A worker without credentials waits for them rather than failing, so the login above is enough to
start it - but credentials written inside the container go with the container, so put the key into
the environment (or a mounted file at `/usr/local/euclid-wrk/.euclid/credentials`) to keep it across
`docker compose up`. The applications' ports need no publishing: the gateway reaches them over the
compose network. Set an option either through the environment or as the container's `command:`,
not both - an option given twice is refused.

To keep what you store, point the same image at MongoDB: mount a configuration with
`euclid.database.backend` set to `mongodb` and fill in the `euclid.mongodb` block - see
[Configuration](#configuration) and [Running without a database](#running-without-a-database) for what
each backend does and does not do.

Native packages for Debian/Ubuntu, RHEL/Fedora, macOS and Windows are under
[Installation](#installation), and [Build from source](#build-from-source) if you would rather compile
it.

---

## Signing

A request reaches the gateway with one of three credentials.

| Scheme           | Header(s)                                        | Used by                                                                     |
|------------------|--------------------------------------------------|-----------------------------------------------------------------------------|
| **Bearer token** | `Authorization: Bearer <jwt>`                    | `eam login` sessions; the RUI by default                                    |
| **RFC 9421**     | `Signature`, `Signature-Input`, `Content-Digest` | `euclid-cli` by default, the RUI when signing, and every euclid application |
| **SigV4**        | `Authorization: AWS4-HMAC-SHA256 ...`            | clients that need AWS compatibility (`--signature sigv4`)                   |

[RFC 9421](https://www.rfc-editor.org/rfc/rfc9421) HTTP Message Signatures is the default for signed calls. It proves
the request with the same access key SigV4 uses, but says so in an open standard: the signature lives in
`Signature`/`Signature-Input`, and the body is bound through a `Content-Digest` header
([RFC 9530](https://www.rfc-editor.org/rfc/rfc9530))
that means something on its own rather than being folded into a proprietary canonical string.

The server does not take a signature on trust:

- the covered components are **fixed by the server**, not negotiated - a signature that covers less than method, path,
  authority, content-digest and euclid's routing headers is rejected;
- the algorithm is fixed, so there is nothing to downgrade;
- `Content-Digest` is recomputed from the body actually received and compared before the signature means anything;
- `created` must sit within a 15-minute window, in either direction;
- digests and signatures are compared in constant time.

Switch a single call with `--signature sigv4`, or an installation with `euclid.cli.signature` in the configuration file.

---

## Architecture

- **Gateway** (`euclid-mgr`) - single HTTP (S) entry point. Authenticates the caller, identifies the target service from
  the `x-euclid-target` header, then forwards the request asynchronously over a Unix domain socket to one instance of
  that module. Long-polling callers park on the gateway's I/O context rather than holding a worker thread, so a module's
  concurrency is bounded by its own instances and threads rather than by the gateway.
- **Modules** (`euclid-eam`, `euclid-eqs`, `euclid-emo`, ...) - independent processes, started and supervised by the
  gateway, each owning one service's logic and its own socket.
- **API gateway** (`euclid-eag`) - a second, quite different listener. Where the gateway above speaks euclid's own
  protocol and routes by `x-euclid-target`, this one speaks nothing but HTTP and routes by path, to the application
  instances EAP is running. It exists because an autoscaled application has no fixed address: its instances come and go
  and their ports change, so nothing outside can be told where to send a request. Each route decides what it requires of
  a caller - nothing, a euclid credential, or HTTP Basic against a euclid password, which is the one that makes a
  browser
  prompt. A route may also name a euclid module and one of its actions, which is how something outside reaches
  `eam login` without a second port to talk to. Each of its listeners says what it speaks - `"protocol": "http"` or
  `"https"` - and an HTTPS one terminates TLS itself with a certificate held by EKM
  (`euclid-cli ekm import-certificate`),
  generating a self-signed one if it has not been given any, so an installation can serve HTTPS before anybody has
  bought
  it a certificate. `euclid-cli eag list-listeners` reports what it ended up bound to: which port speaks what, and
  whether the certificate behind an HTTPS one is somebody's or that self-signed stopgap.
- **Storage** - `euclid.database.backend` selects `mongodb` (persistent), `emd` (in memory, shared by every module,
  wiped on restart) or `memory` (in memory, private to one process). ESM object files are named after a generated UUID
  and stored fanned out over
  two levels of that name (`<data-dir>/objects/96/71/96719be3-…`): one directory per object storage stops being viable
  at a few million files, where ext4's directory index reaches its maximum depth and refuses new names with ENOSPC on a
  disk that is nearly empty. Two levels is 65,536 directories with the same room again in each, so the ceiling moves
  from millions of objects to billions. Objects written before the fan-out are still read and deleted where they are,
  so nothing has to be migrated.
- **Secrets** - ESS holds the passwords, connection strings and tokens the things euclid runs need in order to reach
  anything else, so they do not end up in a configuration file, an environment variable or a deployment script. Every
  value is encrypted under an EKM key before it is stored and decrypted only by `ess get-secret`: the key management
  module keeps the key, the secrets store keeps the ciphertext, and a copy of either alone - a database dump, a backup -
  is worth nothing. A secret records which key it was written under, so one can be re-keyed without touching any other,
  and a secret that names no key gets the namespace's own, which the module creates the first time something needs it.
- **CLI** (`euclid-cli`) - talks to the gateway over HTTPS; credentials are cached under `$HOME/.euclid/credentials`
  after `euclid-cli eam login`.
- **Names** - a queue, topic, bucket or secret may be named rather than spelled out as a full ERN. The server resolves
  a bare name in the caller's own account and namespace, which is what keeps account, region and namespace out of client
  configuration entirely - and means a name can never reach another namespace.

---

## Installation

### Docker

```bash
docker run -d --name euclid -p 5566:5566 -p 4567:4567 -p 8080:8080 jensvogt/euclid:latest
```

The image needs no database: it ships with `euclid.database.backend` set to `emd`, the in-memory store
held by its own module, and keeps nothing across a restart. To persist, mount a configuration over
`/usr/local/euclid/etc/euclid.json` with the backend set to `mongodb` and the `euclid.mongodb` block
filled in. The ports are the gateway (5566), the UI (4567) and the API gateway (8080).

### Debian / Ubuntu

```bash
wget https://jensvogt.github.io/euclid/euclid-<version>-amd64.deb
sudo apt install ./euclid-<version>-amd64.deb
```

The server package installs the manager only. Every application is run by a worker, so for the
manager's own host to run applications too, install the worker package of the same version on top:

```bash
wget https://jensvogt.github.io/euclid/euclid-wrk-<version>-amd64.deb
sudo apt install ./euclid-wrk-<version>-amd64.deb
```

It then becomes the **local node**, which the manager configures and provisions itself, so there is
nothing to set up. See [the local node](#the-local-node) below.

Or add the signed APT repository once, then install/upgrade via `apt`:

```bash
curl -fsSL https://jensvogt.github.io/euclid/apt/euclid-archive-keyring.asc | sudo gpg --dearmor -o /usr/share/keyrings/euclid-archive-keyring.gpg
echo "deb [arch=amd64,arm64 signed-by=/usr/share/keyrings/euclid-archive-keyring.gpg] https://jensvogt.github.io/euclid/apt stable main" | sudo tee /etc/apt/sources.list.d/euclid.list
sudo apt update
sudo apt install euclid
sudo apt install euclid-wrk      # only if this host should run applications too (the local node)
```

`arch=amd64,arm64` names what the repository actually publishes. Without it, `apt` asks this
repository for every architecture the machine has enabled and reports each one it does not find:

```
Notice: Skipping acquire of configured file 'main/binary-armhf/Packages' as repository
'https://jensvogt.github.io/euclid/apt stable InRelease' doesn't support architecture 'armhf'
```

That is a notice rather than an error - the packages for the machine's own architecture are still
fetched and installed - but it appears on every `apt update`. It is most often seen on 64-bit
Raspberry Pi OS, which enables `armhf` alongside `arm64` for compatibility, and on `amd64` machines
with `i386` enabled. Pinning the architectures stops `apt` asking for what was never there.

**32-bit is not published.** The release builds `amd64` and `arm64` and nothing else, so there is no
`armhf` or `i386` package to install. Nor has euclid been built or tested on a 32-bit target: sizes
and counters are carried as `long` in places, which is 64-bit on both published architectures and
would not be on either 32-bit one, and nothing in the build asserts otherwise. On a Raspberry Pi,
install the 64-bit Raspberry Pi OS and use `arm64`.

### RPM (RHEL / Fedora)

```bash
wget https://jensvogt.github.io/euclid/euclid-<version>-1.x86_64.rpm
sudo rpm -i euclid-<version>-1.x86_64.rpm

# only if this host should run applications too (the local node)
wget https://jensvogt.github.io/euclid/euclid-wrk-<version>-1.x86_64.rpm
sudo rpm -i euclid-wrk-<version>-1.x86_64.rpm
```

### macOS

```bash
wget https://jensvogt.github.io/euclid/euclid-<version>-macos.tgz
tar -xzf euclid-<version>-macos.tgz
```

### Windows

Download `euclid-<version>-amd64.msi` from the
[releases page](https://github.com/jensvogt/euclid/releases) and run it, or install it unattended:

```powershell
msiexec /i euclid-<version>-amd64.msi /qn
```

It registers and starts the `euclid` service. Installing a newer package over an existing
installation upgrades it in place: the service is stopped, the binaries and the web frontend are
replaced, and `etc\euclid.json`, the TLS certificate, its key and the SSH host key are left exactly
as they are — an installation's configuration and its identity belong to the installation, not to
the package. The one exception is a gateway certificate that names no host at all, which is what
releases up to 1.2.16 shipped: the manager moves it aside and generates one for this host. Whatever is under `data\` is
untouched, by an upgrade and by an uninstall alike.

### The CLI on its own

The packages above all contain `euclid-cli`, because a server is usually administered from the
machine it runs on. For a machine that only ever talks to a euclid somewhere else - a workstation,
a build agent, a container - there is a package with just the command and its manual pages, and
none of the module binaries, systemd unit or service account a server needs:

```bash
sudo apt install euclid-cli          # from the APT repository added above
```

```bash
wget https://jensvogt.github.io/euclid/euclid-cli-<version>-amd64.deb
sudo apt install ./euclid-cli-<version>-amd64.deb
```

```bash
wget https://jensvogt.github.io/euclid/euclid-cli-<version>-1.x86_64.rpm
sudo rpm -i euclid-cli-<version>-1.x86_64.rpm
```

On Linux both packages install the same command at the same path, so a machine wants one or the
other: installing `euclid` where `euclid-cli` is present replaces it, and vice versa.

macOS - unpacks straight into `/usr/local`, which puts the command on the PATH and the manual
pages where `man` looks for them:

```bash
wget https://jensvogt.github.io/euclid/euclid-cli-<version>-macos.tgz
sudo tar -xzf euclid-cli-<version>-macos.tgz -C /usr/local
```

Windows - download and run `euclid-cli-<version>-amd64.msi`, which installs the command and adds
it to the system PATH (`msiexec /i euclid-cli-<version>-amd64.msi /qn` to do it unattended). Open a
new terminal afterwards; an existing one keeps the PATH it started with.

Then point it at the server:

```bash
euclid-cli --endpoint https://euclid.example.com eam login --user jens --password <secret>
```

### The worker on its own

A worker node runs the applications a euclid places on it and nothing else — no modules, no
database credentials, nothing listening. So it has its own package too, carrying `euclid-wrk`, its
own configuration file and its own service definition, and deliberately not the manager's
`euclid.json`: that file holds `euclid.modules.eam.jwt-secret`, and a worker **refuses to start** if
it finds that key, because anything holding it can mint a bearer token for any principal in the
installation. See [worker nodes](docs/worker-nodes.md) §3.2.

```bash
sudo apt install euclid-wrk          # from the APT repository added above
```

```bash
wget https://jensvogt.github.io/euclid/euclid-wrk-<version>-amd64.deb
sudo apt install ./euclid-wrk-<version>-amd64.deb
```

```bash
wget https://jensvogt.github.io/euclid/euclid-wrk-<version>-1.x86_64.rpm
sudo rpm -i euclid-wrk-<version>-1.x86_64.rpm
```

These create an unprivileged `euclid-wrk` account — not `euclid`'s, since a worker host is not a
euclid host — and enable the service without starting it. A worker can do nothing until it has an
endpoint and a login, and one that restart-loops from the moment it is installed buries the message
saying so.

First, once, from an administrator's session anywhere: a principal for the node, holding the
built-in `node` role — exactly what a worker calls as itself, and nothing an operator does to a node:

```bash
euclid-cli eam register --user raspi-01 --email raspi-01@example.invalid --password <secret> \
    --region eu-central-1 --account-id <account>
# account-wide: neither --namespace nor --resource, so every bucket an artifact may be in
euclid-cli eam grant-role --role node --principal ern:eam:eu-central-1:<account>:user:raspi-01
```

A worker is known by its region, account and namespace together with its name. It is given applications
of its own account only and, when it names a namespace - `euclid.worker.namespace`, `--namespace`, or the
one it was logged in to - of that namespace only; without one it serves the whole account. So a worker for
`dev` and one for `prod` can share a host and a name without touching each other's applications. See
[worker nodes](docs/worker-nodes.md) §7.

Then on the worker host, finish the configuration, log in as that principal, and start it:

```bash
sudo apt install euclid-cli                           # the login below needs it; the worker
                                                      # package does not carry it
sudoedit /usr/local/euclid-wrk/etc/euclid-wrk.json    # euclid.worker.endpoint

# -H so the credentials land in euclid-wrk's own home, which is where the service looks for them.
sudo -H -u euclid-wrk euclid-cli --endpoint https://euclid.example.com \
    eam login --user <this node's principal> --password <secret>

sudo systemctl start euclid-wrk
```

A worker is an ordinary euclid client and logs in the way any other does — there is no separate
worker identity mechanism, which is what keeps its role, its grants and its audit trail ordinary.
How the credentials then work:

- **The worker's own.** The login writes a session token *and* a long-lived access key (EAM creates
  one on login if the user has none) to `~euclid-wrk/.euclid/credentials` - on Linux
  `/usr/local/euclid-wrk/.euclid/credentials`, the account's home being the worker's own tree. The worker signs every
  request with the key, so the session expiring does not stop it, and the login is needed once.
- **Registration is not a separate step.** It is the worker's first signed request. The node name
  is bound to the principal that registers it first: another principal is refused that name until
  an administrator frees it with `euclid-cli eap delete-node`.
- **The applications' own.** Each renewal says which instances the node is to run, and for each one
  the worker asks the master for that instance's credentials (`eap:issue-instance-credentials`) —
  refused for an instance not assigned to this node under a live lease. The master mints a
  short-lived token for the application's principal; the worker writes it where the instance reads
  it and replaces it halfway through its life.
- **Never the signing secret.** A worker refuses to start if its configuration holds
  `euclid.modules.eam.jwt-secret`: anything holding it could mint a token for any principal.

### The local node

On Linux the manager's own host can run a worker too: install `euclid-wrk` on top of the server
package, and the manager provisions it — there is nothing to log in or configure. Installing the
worker adds the manager's account to the worker's group and restarts the manager once, and from then
on, whenever EAP starts it makes sure
a `local-node` principal exists (no login, one access key, the `node` role), and writes the
worker's credentials and its whole configuration to `/usr/local/euclid/data/local-node/`,
generated from the manager's own: the gateway's port and certificate, this host's runtimes, a port
range of its own. Both files are readable by the worker's group only, and nothing else from
`euclid.json` reaches them. A systemd drop-in that comes with the server package points
`euclid-wrk.service` at that configuration, and the worker waits for the files rather than failing
without them. Without the worker package there is no local node: EAP sees that the `euclid-wrk`
group does not exist and provisions nothing, and the drop-in names a unit that is not installed.

The node registers as `local`, labelled `local=true`. Until every application runs on a worker
(see [worker nodes](docs/worker-nodes.md) §13.4), an application is placed on it by asking for that
label:

```bash
euclid-cli eap list-nodes                       # local, live
# in the application's definition:  "nodeLabels": {"local": "true"}
```

It is configured in `euclid.json` under `euclid.modules.eap.local-node` — `enabled`, `name`, its
port range — and turned off by setting `enabled` to `false`. macOS, Windows and the Docker image do
not set it up yet.

macOS — unpacks into `/usr/local/euclid-wrk`, the same tree the Linux packages use. A tarball
cannot create an account or load a daemon, so those two steps are yours:

```bash
wget https://jensvogt.github.io/euclid/euclid-wrk-<version>-macos.tgz
sudo tar -xzf euclid-wrk-<version>-macos.tgz -C /usr/local

# The account the daemon runs as. Not root: the applications a worker starts are forked from it and
# inherit what it may do, and macOS has no ProtectSystem=strict to fall back on. launchd refuses to
# load the job until this exists.
#
# 399 is in the range macOS keeps for system accounts; check it is free on this machine first, since
# a duplicate id makes two accounts one as far as the filesystem is concerned:
#   dscl . -list /Users UniqueID | awk '$2 == 399'
sudo dscl . -create /Groups/_euclid-wrk PrimaryGroupID 399
sudo dscl . -create /Users/_euclid-wrk UserShell /usr/bin/false
sudo dscl . -create /Users/_euclid-wrk UniqueID 399
sudo dscl . -create /Users/_euclid-wrk PrimaryGroupID 399
sudo dscl . -create /Users/_euclid-wrk NFSHomeDirectory /usr/local/euclid-wrk
sudo dscl . -create /Users/_euclid-wrk RealName "Euclid Worker Node"

# Everything a worker writes, and nothing else: logs/ its log files; data/ fetched artifacts and
# each instance's credentials, nothing durable, so it can be thrown away without losing anything;
# data/tmp the job's TMPDIR, temporary files and Unix sockets the account can clean up itself; and
# .euclid its own login. bin/ and etc/ stay root's.
sudo mkdir -p /usr/local/euclid-wrk/logs /usr/local/euclid-wrk/data/tmp /usr/local/euclid-wrk/.euclid
sudo chown -R _euclid-wrk:_euclid-wrk /usr/local/euclid-wrk/logs /usr/local/euclid-wrk/data \
    /usr/local/euclid-wrk/.euclid
sudo chmod 0750 /usr/local/euclid-wrk/logs /usr/local/euclid-wrk/data /usr/local/euclid-wrk/data/tmp
sudo chmod 0700 /usr/local/euclid-wrk/.euclid
sudo chown root:_euclid-wrk /usr/local/euclid-wrk/etc/euclid-wrk.json
sudo chmod 0640 /usr/local/euclid-wrk/etc/euclid-wrk.json

sudo vi /usr/local/euclid-wrk/etc/euclid-wrk.json      # euclid.worker.endpoint

# The login needs euclid-cli, which this package does not carry - unpack the CLI tarball above if
# it is not already here. -H puts the credentials in _euclid-wrk's own home, /usr/local/euclid-wrk,
# which is exactly the path euclid.worker.credentials names: the configuration
# spells it out rather than relying on HOME, because launchd does not promise a daemon the one its
# user record gives.
sudo -H -u _euclid-wrk euclid-cli --endpoint https://euclid.example.com \
    eam login --user <this node's principal> --password <secret>

# /Library/LaunchDaemons is the only directory launchd reads system daemons from, and it will reject
# a job file that is not root-owned 0644.
sudo install -o root -g wheel -m 0644 \
    /usr/local/euclid-wrk/etc/de.jensvogt.euclid-wrk.plist /Library/LaunchDaemons/
sudo launchctl bootstrap system /Library/LaunchDaemons/de.jensvogt.euclid-wrk.plist
```

Upgrading a macOS worker installed before the move to `/usr/local/euclid-wrk` (binary and
configuration under `/usr/local/euclid`, state under `/usr/local/var/euclid-wrk`): unpack the new
tarball and run the account-independent steps above, then carry over the configuration and the
login, point the account's home at the new tree and reload the job:

```bash
sudo launchctl bootout system /Library/LaunchDaemons/de.jensvogt.euclid-wrk.plist
sudo sed -e 's#/usr/local/var/euclid-wrk/log#/usr/local/euclid-wrk/logs#g' \
         -e 's#/usr/local/var/euclid-wrk/.euclid#/usr/local/euclid-wrk/.euclid#g' \
         -e 's#/usr/local/var/euclid-wrk#/usr/local/euclid-wrk/data#g' \
         /usr/local/euclid/etc/euclid-wrk.json | sudo tee /usr/local/euclid-wrk/etc/euclid-wrk.json >/dev/null
sudo cp -Rp /usr/local/var/euclid-wrk/.euclid/. /usr/local/euclid-wrk/.euclid/
sudo dscl . -create /Users/_euclid-wrk NFSHomeDirectory /usr/local/euclid-wrk
sudo install -o root -g wheel -m 0644 \
    /usr/local/euclid-wrk/etc/de.jensvogt.euclid-wrk.plist /Library/LaunchDaemons/
sudo launchctl bootstrap system /Library/LaunchDaemons/de.jensvogt.euclid-wrk.plist
# then, once it runs: /usr/local/euclid/bin/euclid-wrk, /usr/local/euclid/etc/euclid-wrk.json,
# the old plist copy beside it and /usr/local/var/euclid-wrk can be removed
```

Windows — download and run `euclid-wrk-<version>-amd64.msi`, which installs the binary and registers
the `euclid-wrk` service. See [the MSI notes](dist/win32/msi/README.md) for the credentials copy that
step needs.

One host can run several workers, one per namespace for example: `euclid-wrk@<name>.service` on Linux,
a service `euclid-wrk-<name>` on Windows. See "Several workers on one host" in `euclid-wrk(8)`.

### Build from source

```bash
git clone https://github.com/jensvogt/euclid.git
cd euclid
cmake -B build -DCMAKE_TOOLCHAIN_FILE=<path-to-vcpkg>/scripts/buildsystems/vcpkg.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Builds carry warnings, hardening flags (RELRO, stack protector, `_GLIBCXX_ASSERTIONS`) and an
optional sanitizer configuration - see [docs/hardening.md](docs/hardening.md).

Requires a C++23 compiler (GCC 14+/Clang), CMake 3.28+, and
[vcpkg](https://github.com/microsoft/vcpkg) (dependencies are resolved from
`vcpkg.json` automatically). Binaries land in `build/bin/`.

The shipped `dist/*/etc/euclid.json` configurations expect MongoDB. To run a build without one, set
`euclid.database.backend` to `emd` and activate the `emd` module, as `dist/docker/etc/euclid.json`
does - see [Running without a database](#running-without-a-database):

```bash
sudo ./build/bin/euclid-mgr --config dist/docker/etc/euclid.json
```

---

## Configuration

Every process reads the same JSON config (`--config <path>`, default
`/etc/euclid/euclid.json`; see `dist/linux/etc/euclid.json` for the full, commented reference). Key defaults:

| Setting                                         | Default                        | Purpose                                                                                                                                                                                                                                                                                                                                    |
|-------------------------------------------------|--------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `euclid.gateway.http.port`                      | 5566                           | Gateway HTTP(S) entry point                                                                                                                                                                                                                                                                                                                |
| `euclid.gateway.tls.cert-file` / `key-file`     | `etc/euclid_cert.crt` / `.key` | The gateway's certificate and key. Generated on first start when missing, self-signed, for this host's name, every address on its interfaces and loopback - copy the certificate to every worker, where `euclid.worker.ca-cert` points. A certificate naming no host is replaced the same way; any other is left alone                     |
| `euclid.gateway.tls.alt-names`                  | `[]`                           | Further host names and addresses a generated certificate is valid for - a DNS alias, an address behind NAT, the host's address for a container                                                                                                                                                                                             |
| `euclid.gateway.websocket.enabled`              | true                           | Accept websocket upgrades on the gateway HTTP(S) port                                                                                                                                                                                                                                                                                      |
| `euclid.gateway.websocket.max-message-size`     | 1048576                        | Max inbound websocket frame size, in bytes                                                                                                                                                                                                                                                                                                 |
| `euclid.gateway.websocket.idle-timeout-seconds` | 300                            | Websocket ping/pong idle timeout                                                                                                                                                                                                                                                                                                           |
| `euclid.gateway.event-socket-path`              | (none)                         | Unix domain socket modules push business events to, for websocket clients (`Core::EventPusher`)                                                                                                                                                                                                                                            |
| `euclid.gateway.frontend.enabled`               | true                           | Serve the [euclid-web](https://github.com/jensvogt/euclid-web) admin UI from the gateway port - see [The web UI](#the-web-ui)                                                                                                                                                                                                              |
| `euclid.gateway.frontend.directory`             | `/usr/local/euclid/frontend`   | Directory the euclid-web build was installed into; nothing is served if it does not exist                                                                                                                                                                                                                                                  |
| `euclid.gateway.frontend.cache-seconds`         | 3600                           | How long a browser may keep an asset; `index.html` is never cached, so a deploy is picked up on the next reload                                                                                                                                                                                                                            |
| `euclid.database.backend`                       | mongodb                        | `mongodb`, `emd` (the shared in-memory store) or `memory` (in-process) - see [Running without a database](#running-without-a-database)                                                                                                                                                                                                     |
| `euclid.modules.emd.socketPath`                 | (none)                         | Socket the memory database listens on; every module reaches the store here                                                                                                                                                                                                                                                                 |
| `euclid.modules.emd.connect-timeout-ms`         | 1000                           | How long a module retries reaching the store before a query fails                                                                                                                                                                                                                                                                          |
| `euclid.logging.level`                          | info                           | Level every channel logs at unless it says otherwise                                                                                                                                                                                                                                                                                       |
| `euclid.logging.channels`                       | (none)                         | Per-channel levels, e.g. `{"app.parser": "off"}` - see [Logging channels](#logging-channels)                                                                                                                                                                                                                                               |
| `euclid.modules.eqs.priority-weights`           | 4:2:1                          | HIGH:MEDIUM:LOW receive weighting                                                                                                                                                                                                                                                                                                          |
| `euclid.modules.ens.retention-period`           | 1209600                        | How long a published message is kept, in seconds (14 days); a topic can override it with `ens set-topic-retention`                                                                                                                                                                                                                         |
| `euclid.modules.eag.port`                       | 8080                           | API gateway listener; ignored when `listeners` is set                                                                                                                                                                                                                                                                                      |
| `euclid.modules.eag.listeners`                  | 8080/8081/8082                 | One listener per namespace, keyed by namespace - for an installation serving more than one environment. Each takes `port`, and optionally `protocol` (`http`/`https`) and `certificate`. Shipped as `development`/`integration`/`production`, all above 1024: euclid runs unprivileged, so 80 would fail to bind - see `euclid-cli-eag(1)` |
| `euclid.modules.eag.protocol`                   | http                           | What the single listener speaks, when `listeners` is not set                                                                                                                                                                                                                                                                               |
| `euclid.modules.eag.certificate`                | (none)                         | Name of the EKM certificate an HTTPS listener serves; a self-signed one is generated under that name if it does not exist                                                                                                                                                                                                                  |
| `euclid.modules.eag.basic-auth-cache-seconds`   | 60                             | How long a verified Basic credential stays verified; 0 checks every request                                                                                                                                                                                                                                                                |
| `euclid.modules.eap.http-port-min` / `-max`     | 9000 / 9999                    | Range the manager hands application instances their own HTTP port from                                                                                                                                                                                                                                                                     |
| `euclid.modules.eap.bucket`                     | apps                           | Bucket applications are deployed from. EAP creates it when it starts, in each configured account and in each of its namespaces, unless it is there already. Set empty to create none                                                                                                                                                       |
| `euclid.modules.eam.oidc.enabled`               | false                          | Offer login through an OpenID Connect provider alongside passwords - see [Signing in with an identity provider](#signing-in-with-an-identity-provider)                                                                                                                                                                                     |
| `euclid.modules.eam.saml.enabled`               | false                          | Offer login through a SAML 2.0 identity provider, the same way                                                                                                                                                                                                                                                                             |

### Signing in with an identity provider

People can sign in with an existing account at an identity provider - OneLogin, Okta, Entra ID, Keycloak - instead of a
euclid password, over **OpenID Connect** or **SAML 2.0**. Euclid is the relying party (the service provider, in SAML's
words): the provider proves who somebody is, and euclid issues the session it would have issued anyway. The token, the
SigV4 access key and the grants are the same ones a password login produces, and nothing downstream can tell the three
apart.

Both can be enabled at once - they are separate blocks and separate endpoints, and a person can be federated through
either.

#### OpenID Connect

Register euclid with the provider as a web application, then fill in the `oidc` block of the `eam` module:

```json
"eam": {
  "oidc": {
    "enabled": true,
    "issuer": "https://your-subdomain.onelogin.com/oidc/2",
    "client-id": "...",
    "client-secret": "...",
    "redirect-uri": "https://euclid.example.com:5566/eam/oidc/callback",
    "username-claim": "preferred_username",
    "jit-provisioning": true,
    "link-existing-users": false
  }
}
```

The three endpoints are discovered from the issuer, so only these have to be configured. Register two redirect URIs with
the provider: the `redirect-uri` above, for signing in through a browser, and a wildcard loopback URI
(`http://127.0.0.1:*/callback`) for the CLI, which catches its own callback on a port it owns for the length of one
login. Then:

```bash
euclid-cli eam login --oidc          # opens a browser; no password is asked for or sent
```

A browser can also be pointed straight at `https://<gateway>/eam/oidc/authorize`, which redirects to the provider and
completes at `/eam/oidc/callback`; add `?return-to=<url>` to have the browser sent on to your own page afterwards, with
the token in the URL fragment. Because that redirect carries the token, where it may point is configured rather than
chosen by whoever built the link - a path on the gateway is always allowed, and anywhere else has to be listed:

```json
"return-to-prefixes": [
  "https://console.example.com/"
]
```

A front end that would rather drive the flow itself posts to the `oidc-authorize` and `oidc-login` actions, the same two
the CLI uses.

Two things are worth deciding deliberately:

- **`jit-provisioning`** (on by default) creates a euclid user the first time somebody signs in, with **nothing
  granted**. The provider says who a person is; what they may do here is still euclid's question, answered with
  `euclid-cli eam grant-role`. Turn it off to refuse anybody an administrator has not created first.
- **`link-existing-users`** (off by default) decides whether a federated login may adopt an existing euclid user of the
  same name. Off, because with it on, whoever the provider calls `admin` becomes euclid's `admin`. Turn it on only where
  the provider is genuinely the authority on user names.

A person is matched on the provider's `sub` claim, not on their name or email address, so renaming somebody in the
provider does not give them a second account - and somebody who inherits a recycled email address does not inherit an
account with it.

#### SAML 2.0

Register euclid as an application in the provider and paste in what it asks for - euclid publishes its own metadata at
`https://<gateway>/eam/saml/metadata`, which most providers will read directly. Then fill in the `saml` block from the
provider's own metadata:

```json
"eam": {
  "saml": {
    "enabled": true,
    "entity-id": "https://euclid.example.com:5566/eam/saml/metadata",
    "acs-url": "https://euclid.example.com:5566/eam/saml/acs",
    "idp-entity-id": "https://app.onelogin.com/saml/metadata/abc123",
    "idp-sso-url": "https://your-subdomain.onelogin.com/trust/saml2/http-redirect/sso/abc123",
    "idp-certificate-file": "/usr/local/euclid/etc/saml-idp.crt",
    "username-attribute": "",
    "jit-provisioning": true,
    "allow-idp-initiated": false
  }
}
```

`idp-certificate-file` is the provider's signing certificate, downloaded from the same page as the SSO URL. It is the
whole basis for trusting an assertion, so it is required - there is no discovery to fall back on and no "trust on first
use". Assertions have to be signed and unencrypted; assertion encryption is not supported and is refused with a message
saying so.

```bash
euclid-cli eam login --saml       # opens a browser; the CLI needs nothing registered with the provider
```

A browser can go straight to `https://<gateway>/eam/saml/login`, and `?return-to=<url>` works exactly as it does for
OIDC. `allow-idp-initiated` decides whether an assertion that answers no request of euclid's - somebody clicking the
euclid tile in the provider's portal - is accepted; it is off by default, because such an assertion cannot be tied to a
login euclid started.

The same `jit-provisioning` and `link-existing-users` rules apply as for OIDC, and a person is matched on the
assertion's
NameID for the same reason. Each assertion is accepted once: its ID is recorded against the user until it expires, so a
captured assertion cannot be replayed - including at a different eam instance.

#### SAML without a browser (OneLogin's API)

OneLogin can also mint an assertion over its API, for a login that has to run where no browser can - a scheduled job, a
container, an ssh session. `euclid-cli` speaks that flow directly:

```bash
euclid-cli eam login --onelogin                       # asks for the password, computes the one-time code
euclid-cli eam login --onelogin --application prod    # when several applications are configured
```

The CLI authenticates itself to OneLogin with an **API credential pair** (Administration → Developers → API
Credentials - not an OIDC client and not a SAML entity), signs the person in with their password and second factor, and
posts the resulting assertion to euclid's ACS, which verifies it exactly as it verifies one that arrived through a
browser. The password and the one-time code go to OneLogin and nowhere else.

```json
"cli": {
  "onelogin": {
    "sub-domain": "your-subdomain",
    "client-id": "...",
    "client-secret": "...",
    "user": "you@example.com",
    "app-ids": {
      "int": "111111",
      "prod": "222222"
    },
    "otp-key": ""
  }
}
```

Every value can come from the file or from the environment (`EUCLID_ONELOGIN_PASSWORD`, `EUCLID_ONELOGIN_OTP_KEY`,
`EUCLID_ONELOGIN_CLIENT_ID`, ...), and the environment wins over the file. `--password` and `--otp` win over both, at
the
cost of standing in the shell history and the process list. The two personal ones can also be left out
entirely and typed instead:

```
$ euclid-cli eam login --user jens.vogt@example.com --onelogin --application int
Asking OneLogin for a SAML assertion ...
OneLogin one-time code (OneLogin Protect): 424242
```

The password is asked for without echo; the code is asked for only if OneLogin actually wants one and no seed is
configured, and at the moment it is wanted rather than up front, so what you type has its full thirty seconds. A code
the
provider refuses is asked for again rather than throwing the login away.

With more than one second factor enrolled, the CLI lists them and asks which one - because a code from the wrong
authenticator is refused with a message that never says so:

```
OneLogin has more than one second factor enrolled:
  1) OneLogin Protect (111)
  2) Google Authenticator (222)
Which one? [1] 2
```

`--device "Google Authenticator"` (or just `--device google`, or the numeric ID, or `onelogin.device` in the file) skips
the question. Where
there is no terminal - a scheduled job - the login says so instead of waiting, and `otp-key` or`EUCLID_ONELOGIN_OTP_KEY`
is what makes it unattended. Keeping a TOTP seed beside the password turns two factors back into one, so it is worth
supplying the seed only where nobody can be asked.

Setting the server side up from this flow is otherwise circular - euclid refuses an assertion until it knows the
provider, and what it needs to know is written in the assertion - so the CLI will read one out instead of posting it:

```bash
$ euclid-cli eam login --onelogin --application int --show-assertion
What the assertion says (unverified - this is what the document claims):

  euclid.modules.eam.saml.idp-entity-id : https://app.onelogin.com/saml/metadata/abc123
  euclid.modules.eam.saml.entity-id     : https://your-service.example.com/saml
  euclid.modules.eam.saml.acs-url       : https://your-service.example.com/saml/acs
  ...
```

Those three have to match what the OneLogin application already says - an application registered for some other service
has that service's audience and recipient, and euclid checks both. The signing certificate is the one thing not in the
assertion; it comes from the application's SSO tab.

One consequence is unavoidable: an assertion fetched this way answers no authentication request of euclid's, so it is
**unsolicited** as far as the service provider is concerned. The installation has to allow those:

```json
"saml": {
  "allow-idp-initiated": true
}
```

An installation that only ever consumes assertions this way needs no `idp-sso-url`: that is where a browser would be
sent, and this flow sends nobody anywhere.

### The web UI

[euclid-web](https://github.com/jensvogt/euclid-web) is served by the gateway itself, on the same port and behind the
same TLS as every API call. Build it and copy the output - `index.html` and the bundles beside it - into
`/usr/local/euclid/frontend`:

```bash
npm run build                                  # in the euclid-web checkout
sudo cp -r dist/euclid-web/browser/* /usr/local/euclid/frontend/
```

`https://<host>:5566/` then answers with the UI, and its own routes (`/buckets`, `/users/42`) answer with it too - the
application resolves those in the browser, so anything that does not name a file on disk is served `index.html` for it
to boot from. A path that names a file which is not there stays a 404, because that is a broken deploy rather than a
route.

Nothing about the API changes: module calls are addressed by the `x-euclid-target` header, which a page load does not
carry, so they are routed before any of this is consulted. An installation that deploys no frontend leaves the
directory absent and the gateway answers exactly as it did before.

### The key/value store

`ekv` holds tables of items: a record identified by a **partition key**, optionally ordered within that partition by a
**sort key**. It is for the data that has no business being an object in a bucket - a record read one at a time by name
and updated in place, rather than a file written once and listed by prefix.

```bash
euclid-cli ekv create-table --name suppliers --partition-key supplierId
euclid-cli ekv put-item --table suppliers --item-file supplier.json
euclid-cli ekv get-item --table suppliers --key '{"supplierId":"4711"}'

# A sort key makes a partition readable as a range
euclid-cli ekv create-table --name deliveries --partition-key supplierId --sort-key deliveredAt
euclid-cli ekv query --table deliveries --partition-key '"4711"' --operator begins-with --value '"2026-09"'
```

Items are ordinary JSON objects, nested as deeply as you like, with no type annotations to write and none to read back -
and the types survive the round trip: a number comes back a number, `3` does not become `3.0`, and an empty object stays
an empty object. Keys are typed when the table is created (`string`, `number` or `binary`), which is what makes a range
query mean what it should: a `number` sort key orders 2, 9, 10, 100 rather than "10" before "9".

Four things are worth knowing before you model against it:

- **`put-item` replaces**, it does not merge. Writing `{"supplierId":"4711","name":"x"}` over a fuller record leaves
  that
  record with two attributes. Read-modify-write until `update-item` exists.
- **Attribute names** may not be empty, start with `$` or contain `.` - refused at the door rather than escaped, so what
  you read back is exactly what you wrote.
- **`_created` and `_modified`** are added to every item that is read. An attribute of the same name would be shadowed.
- **Paging is by page size and index**, as everywhere else in euclid, rather than by cursor.

Not there yet, in the order they are likely to arrive: `update-item` and conditional writes, batch reads and writes,
secondary indexes, a TTL attribute, and item changes published on the event bus.

### The domain name service

`eds` is a DNS server on UDP and TCP port 1053. It answers from the zones you store in it, gives every application,
worker node and the manager a name of its own, and forwards everything else to upstream resolvers if you configure some.

```bash
euclid-cli eds create-zone --name corp.example
euclid-cli eds put-record --zone corp.example --name api --type A --value 10.1.2.3 --value 10.1.2.4
euclid-cli eds put-record --zone corp.example --name www --type CNAME --value api.corp.example
euclid-cli eds get-answer --name www.corp.example

dig @127.0.0.1 -p 1053 www.corp.example
dig @127.0.0.1 -p 1053 image-processing.app.euclid.internal          # every address it runs at
dig @127.0.0.1 -p 1053 _http._tcp.image-processing.app.euclid.internal SRV   # and on which ports
```

The service names live in `euclid.internal` and are rebuilt every few seconds from what is running.

**Using it from the host's normal DNS.** With `systemd-resolved`, a drop-in sends just the EDS domains to port 1053
and leaves everything else where it was. `~` makes each one a routing domain, so short names don't get a suffix
appended. List every zone you create here, then restart `systemd-resolved`:

```ini
# /etc/systemd/resolved.conf.d/euclid.conf
[Resolve]
DNS = 127.0.0.1:1053
Domains = ~euclid.internal ~corp.example
```

Check it with `resolvectl query manager.euclid.internal`, or `getent hosts manager.euclid.internal` to see what
programs see.

**Forwarding other names.** By default EDS refuses names it doesn't hold. Give it an upstream in
`euclid.modules.eds`:

```json
"forwarders": [
  "192.168.178.1"
]
```

Then other names are answered too, for clients in `allow-recursion` (loopback and private ranges by default; keep it
that way, because an open resolver gets abused as a traffic amplifier). Do this even if you only route your own domains
to EDS: `systemd-resolved` may still send it ordinary lookups (`resolvectl query example.org` shows which server
answered), and without a forwarder they are refused before resolved falls back to the next server.

Docker containers don't use the host's resolver; they get the router's address copied in. Docker's `--dns` only takes
port 53, so containers can reach EDS only if it runs on port 53.

See [docs/eds.md](docs/eds.md) for all the names, the other settings, and moving it to port 53.

### Running without a database

`euclid.database.backend: "emd"` runs the whole installation on an in-memory store held by the EMD module, which every
other module reaches over a Unix domain socket. Nothing is written to disk and nothing survives a restart, which is the
point: an installation for a test run, a demo or a container that should leave nothing behind. Activate the module and
let the others declare they need it, exactly as `dist/*/etc/euclid.json` already does:

```json
"emd": {
  "active": true,
  "readiness": "liveness",
  "socketPath": "/var/run/euclid/euclid-emd.sock"
},
"eam": {
  "active": true,
  "dependencies": [
    "emd"
  ]
}
```

The repositories are the ones written for MongoDB - there is one implementation, running against whichever backend is
configured - so a module behaves the same either way. Three things do not carry over, all of them features of the
database rather than of euclid:

- **Monitoring's derived tiers.** EMO's sample-weighted averages and its hourly/daily rollups are aggregation
  pipelines, and the store implements documents rather than an aggregation engine. Samples are still collected, stored
  and listed, and EMO's other work - the queue, bucket and topic recounts every module's counters depend on - is
  unaffected; only the aggregated figures are absent, and the module says so once rather than failing on a timer.
  Metrics that are subtly wrong would be worse than metrics that are missing, which is why they are not computed some
  other way.
- **Event change streams.** The event bus normally tails MongoDB's oplog to be woken the moment an event is published.
  That needs a replica set, so on this backend the bus falls back to its poll, which is what delivers events in either
  case - the change stream only ever made it sooner. Delivery is unchanged; latency is the poll interval.
- **TTL expiry.** An index that expires documents is a background job of the database. Events belonging to an
  abandoned external subscriber are removed when the subscription is, rather than a week later.

### Logging channels

Every log record carries a channel: the name of what produced it. A module logs on its own name (`esm`, `eag`, `mgr`),
and output the manager reads back from a process it started is logged on that
process's channel - `app.<applicationId>` for an application, `module.<name>` for a euclid module.
Each channel can be given its own level, or turned off, so one talkative application does not bury
everything euclid itself has to say:

```json
"logging": {
  "level": "info",
  "channels": {
    "app": "warning",
    // every application euclid runs
    "app.parser": "off",
    // except this one, which says nothing at all
    "esm": "debug"
    // while ESM is being looked at
  }
}
```

A channel with no entry of its own follows the nearest enclosing one - `app` covers `app.parser`
without naming it - and `euclid.logging.level` if none of them says anything. `off` silences a
channel entirely, whatever the severity.

Application and module output defaults to `info` rather than following `euclid.logging.level`,
because it used to bypass the log machinery altogether and was printed whatever the level was;
turning the installation down to `warning` should not silently take an application's own logging
with it.

The levels are re-read on `SIGUSR1`, so they can be changed on a running installation without
restarting anything:

```bash
sudo -e /usr/local/euclid/etc/euclid.json
sudo pkill -USR1 '^euclid-'
```

(Matching on the process name rather than `pkill -f` on the full command line: a `-f` pattern also
matches the `sudo` invocation carrying it, which then takes the signal and dies.)

Nothing else in the file is acted on by that signal. (The manager's `SIGHUP` still means "restart
every module", which is not a price worth paying to turn down a log.)

A single application or module can also be turned down without touching the file at all:

```bash
euclid-cli eap set-log-level --application-id parser --level off
euclid-cli emm set-log-level --module esm --level error
euclid-cli eap set-log-level --application-id parser --level default   # and back
```

The level is stored on the application or module row and applied by the manager on its next
reconcile, within seconds. It restarts nothing: a log level is deliberately not part of what the
manager treats as a change of definition, so silencing something noisy does not bounce its
instances. Both are reported by `list-applications` / `list-modules` as `logLevel`.

These filter what the manager passes on - a line written to standard output arrives as information
and one written to standard error as an error - so they turn things *down* completely and *up* only
as far as what the process already emits. Making a module say more is `euclid.logging.level` in its
own process, which is what `SIGUSR1` re-reads.

### A log file per application

An application's output is written by the process that runs it, usually a worker node, into that
process's own log, mixed with everything else it logs. To read one application on its own, give
each application a file:

```json
"logging": {
  "application-files": true
}
```

Every application then also writes to `<euclid.logging.dir>/<applicationId>.log`. On the local
node that is `/usr/local/euclid-wrk/logs/transformation.log`, for example, since the local node
inherits the setting from the manager's `euclid.json`. The application's lines still go to the
process's own log, the console and the journal as before.

Each file rotates at `file-size-mb` and keeps `file-count` rotated files, in a directory named
after the application (`/usr/local/euclid-wrk/logs/transformation/transformation_1.log`, ...). They
have a directory of their own because rotated files in the same directory would share one limit
with the process's own log, and a busy application would push the worker's history out. The files
use `file-format` and `file-level` like the process's own file, and a channel level such as
`"app.parser": "off"` or `eap set-log-level` applies to the application's file as well.

A file is opened the first time its application writes a line, and is written on the host that
runs the application: an application on another worker node has its file on that node.

---

## Related projects

| Project                                              | What it is                                                                      |
|------------------------------------------------------|---------------------------------------------------------------------------------|
| [euclid-rui](https://github.com/jensvogt/euclid-rui) | Rich client UI (Qt/QML) - browse and administer Euclid                          |
| [euclid-web](https://github.com/jensvogt/euclid-web) | Angular admin UI - browser and administer Euclid                                |
| [euclid-amo](https://github.com/jensvogt/euclid-amo) | Monitoring dashboards (Qt/QML) - a wall of charts and gauges over EMO's metrics |

---

## Client libraries

| Library                                                    | What it is                                                                                     |
|------------------------------------------------------------|------------------------------------------------------------------------------------------------|
| [euclid-jdk](https://github.com/jensvogt/euclid-jdk)       | Java SDK - client library for every module                                                     |
| [euclid-spring](https://github.com/jensvogt/euclid-spring) | Spring Boot starter - Spring annotations, plus autoconfiguration                               |
| [euclid-pdk](https://github.com/jensvogt/euclid-pdk)       | Python client library - client library für Python, no dependencies beyond the standard library |
| [euclid-ndk](https://github.com/jensvogt/euclid-ndk)       | Node.js client library - client library for NodeJS, and no runtime dependencies at all         |
| [euclid-cdk](https://github.com/jensvogt/euclid-cdk)       | C++ client library - client library for C++ as shared and static libraries                     |
| [euclid-rdk](https://github.com/jensvogt/euclid-rdk)       | Rust client library - client library for Rust                                                  |

---

## Contributing

Contributions are welcome, especially:

- New service modules (the gateway already reserves the routing names)
- Broader API coverage for the existing modules
- Bug reports with reproduction steps

Open an issue or PR.

---

## License

[MPL-2.0](LICENSE). Changes to euclid's own source files stay open; using, running or integrating it
puts no obligation on the rest of your code.
