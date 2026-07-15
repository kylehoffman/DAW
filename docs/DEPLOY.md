# Deploying the always-on sync server

Projects live entirely in the sync server's data dir — the append-only op
log (the project itself), version snapshots, and the content-addressed
asset store. Putting that on a small always-on VM gives true async
collaboration: either member works anytime; everyone else converges on
their next connect (the CRDT layer already guarantees this).

## Transport model (read this first)

The C++ client speaks **plain `ws://`** — no TLS yet. Do NOT expose the
server ports to the public internet. Instead, put the VM and every
collaborator's machine on a **Tailscale tailnet**: WireGuard encrypts all
traffic at the network layer, the server runs unmodified, and the P1-era
token-stub auth is acceptable because only tailnet members can reach the
ports at all. Public `wss://` + real membership auth is v1.x work.

## 1. Provision

- Smallest tier anywhere: 1 vCPU, 512 MB–1 GB RAM (the server is a thin
  relay). Hetzner / DigitalOcean / Fly / a free-tier micro instance all work.
- Ubuntu 24.04 LTS, region near the band.
- 10–25 GB disk to start; assets grow with recorded audio — monitor.

## 2. Base setup

```sh
ssh root@<vm-ip>
apt update && apt upgrade -y
adduser daw && usermod -aG sudo daw
su - daw
```

## 3. Node 22 + code

```sh
curl -fsSL https://deb.nodesource.com/setup_22.x | sudo -E bash -
sudo apt install -y nodejs git
git clone https://github.com/kylehoffman/DAW.git
cd DAW/server && npm ci
```

## 4. Tailscale (VM + every collaborator's Mac)

```sh
# VM:
curl -fsSL https://tailscale.com/install.sh | sh && sudo tailscale up
tailscale ip -4       # note the 100.x.y.z address
```

- Macs: install the Tailscale app, sign in to the SAME tailnet.
- Bandmates: Tailscale admin → Users → Invite (or share just the server
  node: admin → Machines → Share).
- Firewall: keep 8765/8766 off the public interface —

```sh
sudo ufw allow in on tailscale0
sudo ufw allow ssh
sudo ufw enable
```

## 5. systemd service

Install [deploy/daw-sync.service](../deploy/daw-sync.service):

```sh
sudo cp ~/DAW/deploy/daw-sync.service /etc/systemd/system/
sudo systemctl enable --now daw-sync
systemctl status daw-sync          # should be active
journalctl -u daw-sync -f          # live logs
```

The data dir `/home/daw/daw-data` holds every project. It lives OUTSIDE
the repo checkout, so code updates never touch it.

## 6. Point the clients at it

On each Mac, either set it once in the app (Settings → "server host" →
the VM's tailnet IP or MagicDNS name, relaunch), or edit
`~/Library/Application Support/DAW/system-config.json`:

```json
{ "serverHost": "100.x.y.z", "serverPort": 8765, "defaultProject": "our-song" }
```

CLI args still override: `"DAW P1" kyle 100.x.y.z 8765 our-song`.
(The asset store is reached automatically at serverPort + 1.)

## 7. Backups

The op log is small and is the crown jewels. Nightly weekly-rotating tarball:

```sh
crontab -e
0 4 * * * tar czf /home/daw/backup-$(date +\%u).tar.gz -C /home/daw daw-data
```

Provider disk snapshots are a fine substitute.

## 8. Updating the server

```sh
cd ~/DAW && git pull && cd server && npm ci && sudo systemctl restart daw-sync
```

Clients reconnect automatically on next launch; in-flight edits are safe
(offline-first: they reconcile on reconnect).

## Verification checklist

- [ ] `systemctl status daw-sync` active; survives `sudo reboot`
- [ ] `tailscale ping <vm>` works from both Macs
- [ ] Two clients on different Macs join one projectId and edit live
- [ ] Quit one client, keep editing on the other, relaunch → converges
- [ ] Versions/History listing works (server-side store)
