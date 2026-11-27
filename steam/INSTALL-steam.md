# Steam ARM64 in Chard

**Chard Arch's installer already installs Steam ARM64 and bubblepatch** — normally there is
nothing to do here. The steps below are the ones from Chard's installer
([`Arch/chariot.sh`](https://github.com/shadowed1/Chard/blob/main/Arch/chariot.sh), by
shadowed1), only for repairing an installation where Steam is missing. Prefer Chard's own
tools first (`chard repair`, `chard reinstall`).

```sh
# 1. Steam ARM64 client (bins_linuxarm64, publicbeta channel)
wget https://client-update.steamstatic.com/bins_linuxarm64_linuxarm64.zip.f523fa87fc6b9b5435a5e7370cb0d664ef53b50b
mv bins_linuxarm64_linuxarm64.zip.f523fa87fc6b9b5435a5e7370cb0d664ef53b50b bins_linuxarm64_linuxarm64.zip
mkdir -p ~/.local/share/Steam/package && echo publicbeta > ~/.local/share/Steam/package/beta
unzip ~/bins_linuxarm64_linuxarm64.zip -d ~/.local/share/Steam/
chmod -R u+rwx ~/.local/share/Steam/steamrtarm64/

# 2. Dependencies
sudo ln -s /usr/lib/libvpx.so.12 /usr/lib/libvpx.so.6
yay -S gtk2
sudo pacman -S sdl2 sdl2_mixer openal libnm libibus lsof

# 3. ~/.steam links
mkdir -p ~/.steam
ln -s ~/.local/share/Steam ~/.steam/steam
ln -s ~/.local/share/Steam ~/.steam/root

# 4. First start (client self-update)
LD_LIBRARY_PATH="$HOME/.local/share/Steam/steamrtarm64:$HOME/.local/share/Steam/steamrtarm64/libs" \
    ~/.local/share/Steam/steamrtarm64/steam
```

5. bwrap for pressure-vessel: [shadowed1/bubblepatch](https://github.com/shadowed1/bubblepatch)
   (a bubblewrap patched for Chard), installed by Chard to `/usr/local/bubblepatch/bin/bwrap`.
   If it is missing, run Chard's `chard_downgrade_bwrap_flatpak` script.
6. In Steam: install **Proton Experimental** (ARM64) and select it for Windows games.
7. Mali stack and launcher: `tools/install.sh all`, then start Steam with `~/test_steam_mali.sh`.

The download URL contains a version hash. If it no longer works, take the current
`bins_linuxarm64_linuxarm64.zip.*` URL from the manifest
`https://client-update.steamstatic.com/steam_client_publicbeta_linuxarm64`.
