# MiWemo

Discover and control Belkin WeMo switches and dimmers from your browser. MiWemo runs on your local network and embeds the dashboard in a C executable.

If a WeMo device no longer works with the Belkin app, MiWemo can still control it as long as it responds on your local network.

## Build and run on Ubuntu

Run these commands from the MiWemo directory.

```sh
sudo apt update
sudo apt install build-essential xxd libevent-dev libcurl4-openssl-dev libxml2-dev libjson-c-dev
make
./wemo-server
```

Open <http://127.0.0.1:8766/> on the server. MiWemo listens on all IPv4 interfaces by default, so you can also open `http://SERVER_IP:8766/` from another device. Replace `SERVER_IP` with the server’s LAN IP, or its VPN IP when connected over a private VPN. The dashboard has no login. Use `--bind 127.0.0.1` for local-only access or `--port 8080` to change the port.

## Use the dashboard

Use **On**, **Off**, and the brightness slider on dimmer cards. **Refresh states** updates known devices. **Discover devices** scans for devices again.

If discovery misses a device, restart with `./wemo-server --device 192.168.1.50:49153`, using the device’s IPv4 address and WeMo service port. To save devices across restarts, add one `IP:port` per line to `wemo-devices.conf` in the directory where you run the server.
