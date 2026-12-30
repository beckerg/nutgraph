# nutgraph: works with BSD make and GNU make (4.0 or later, for !=).

PROG=		nutgraph
PREFIX?=	/usr/local
BINDIR?=	$(PREFIX)/bin
MANDIR?=	$(PREFIX)/share/man/man1
APPDIR?=	$(PREFIX)/share/applications
DATADIR?=	$(PREFIX)/share/$(PROG)
PKG_CONFIG?=	pkg-config

GTK_CFLAGS!=	$(PKG_CONFIG) --cflags gtk+-3.0
GTK_LIBS!=	$(PKG_CONFIG) --libs gtk+-3.0

CFLAGS?=	-O2
CFLAGS+=	-Wall -Wextra $(GTK_CFLAGS)
CFLAGS+=	-DDATADIR=\"$(DATADIR)\"
LDLIBS+=	$(GTK_LIBS) -lm

all: $(PROG)

$(PROG): $(PROG).c Makefile
	$(CC) $(CFLAGS) $(LDFLAGS) -o $(PROG) $(PROG).c $(LDLIBS)

install: $(PROG)
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(MANDIR) $(DESTDIR)$(APPDIR) \
	    $(DESTDIR)$(DATADIR)
	install -m 755 $(PROG) $(DESTDIR)$(BINDIR)/$(PROG)
	install -m 644 $(PROG).1 $(DESTDIR)$(MANDIR)/$(PROG).1
	install -m 644 $(PROG).desktop $(DESTDIR)$(APPDIR)/$(PROG).desktop
	install -m 644 ups-idle.csv $(DESTDIR)$(DATADIR)/ups-idle.csv

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(PROG) $(DESTDIR)$(MANDIR)/$(PROG).1 \
	    $(DESTDIR)$(APPDIR)/$(PROG).desktop \
	    $(DESTDIR)$(DATADIR)/ups-idle.csv

clean:
	rm -f $(PROG)

.PHONY: all install uninstall clean
