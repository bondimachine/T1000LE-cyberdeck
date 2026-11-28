CFLAGS ?= -O2 -Wall -Wextra
LDLIBS += -pthread

t1kfb: t1kfb.c smi.c smi.h pins.h
	$(CC) $(CFLAGS) -pthread -o $@ t1kfb.c smi.c $(LDLIBS)

install: t1kfb
	install -m 755 t1kfb /usr/local/bin/t1kfb
	install -m 755 t1kfb-invert /usr/local/bin/t1kfb-invert
	install -m 755 t1kfb-invert /usr/local/bin/t1kfb-dither
	install -m 644 t1kfb.service /etc/systemd/system/t1kfb.service
	systemctl daemon-reload
	# the unit moved from multi-user.target to sysinit.target: refresh the link
	if systemctl is-enabled -q t1kfb 2>/dev/null; then systemctl reenable t1kfb; fi

clean:
	rm -f t1kfb

.PHONY: install clean
