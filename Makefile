# dacvol - PS5 payload that fixes low USB DAC volume (iFi GO link Max).
# Needs ps5-payload-sdk (https://github.com/ps5-payload-dev/sdk); the v0.45
# zip is kept next to this file. Unzip it somewhere and point PS5_PAYLOAD_SDK at it.
PS5_PAYLOAD_SDK ?= $(HOME)/.local/share/ps5-payload-sdk
PS5_HOST ?= ps5
CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang

dacvol.elf: main.c
	$(CC) -Wall -O1 -g -o $@ $<

# copy to the PS5 (ftpsrv on 2121): the dev dir, plus Payload Manager's entry dir
# with meta.json (its checksum refreshed to match the new ELF)
deploy: dacvol.elf
	sed -i 's/"checksum": "[0-9a-f]*"/"checksum": "'"$$(sha256sum dacvol.elf | cut -d' ' -f1)"'"/' meta.json
	lftp -u anonymous,anonymous ftp://$(PS5_HOST):2121 -e 'put -O /data/dacvol dacvol.elf; mput -O /data/pldmgr/payloads/local/dacvol dacvol.elf meta.json; quit'

# run once via elfldr (port 9021); ARGS e.g. "-r" (read) or "-1 -d 0 -t" (set+latch)
run: 
	printf 'file:/data/dacvol/dacvol.elf?args=%s' "$$(printf '%s' '$(ARGS)' | sed 's/ /%20/g')" | nc -N -w 30 $(PS5_HOST) 9021

log:
	lftp -u anonymous,anonymous ftp://$(PS5_HOST):2121 -e 'cat /data/dacvol/dacvol.log; quit'

clean:
	rm -f dacvol.elf
.PHONY: deploy run log clean
