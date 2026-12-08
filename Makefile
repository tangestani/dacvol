# dacvol - PS5 payload that fixes low USB DAC volume (iFi GO link Max).
# Needs ps5-payload-sdk (https://github.com/ps5-payload-dev/sdk); the v0.45
# zip is kept next to this file. Unzip it somewhere and point PS5_PAYLOAD_SDK at it.
PS5_PAYLOAD_SDK ?= $(HOME)/.local/share/ps5-payload-sdk
PS5_HOST ?= ps5
CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
VERSION := 0.2
GH_REPO := tangestani/dacvol

dacvol.elf: main.c Makefile
	$(CC) -Wall -O1 -g -DDACVOL_VERSION='"$(VERSION)"' -o $@ $<

# Payload Manager catalog for this repo; add this URL as a source in pldmgr:
#   https://github.com/tangestani/dacvol/releases/latest/download/payloads.json
payloads.json: payloads.json.in dacvol.elf
	sed -e 's|@REPO@|$(GH_REPO)|g' -e 's|@VERSION@|$(VERSION)|g' -e "s|@DATE@|$$(date -u +%F)|" \
	    -e "s|@SHA256@|$$(sha256sum dacvol.elf | cut -d' ' -f1)|" payloads.json.in > $@

# publish v$(VERSION) as a GitHub release (dacvol.elf + payloads.json); bump VERSION first.
# The commit must already be pushed.
release: dacvol.elf payloads.json
	gh release create v$(VERSION) dacvol.elf payloads.json -R $(GH_REPO) --target "$$(git rev-parse HEAD)" \
	    --title "dacvol v$(VERSION)" --notes "dacvol v$(VERSION) for PS5 Payload Manager."

# dev copy to the PS5 (ftpsrv on 2121); the pldmgr install comes from the release
deploy: dacvol.elf
	lftp -u anonymous,anonymous ftp://$(PS5_HOST):2121 -e 'put -O /data/dacvol dacvol.elf; quit'

# run once via elfldr (port 9021); ARGS e.g. "-r" (read) or "-1 -d 0 -t" (set+latch)
run:
	printf 'file:/data/dacvol/dacvol.elf?args=%s' "$$(printf '%s' '$(ARGS)' | sed 's/ /%20/g')" | nc -N -w 30 $(PS5_HOST) 9021

log:
	lftp -u anonymous,anonymous ftp://$(PS5_HOST):2121 -e 'cat /data/dacvol/dacvol.log; quit'

clean:
	rm -f dacvol.elf payloads.json
.PHONY: release deploy run log clean
