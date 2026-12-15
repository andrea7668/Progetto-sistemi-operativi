# Makefile per gli esempi sulla memoria (mappa, ricorsione, tocca, cow)
#   make          compila tutti i .c della directory
#   make tocca    compila solo tocca.c
#   make clean    cancella gli eseguibili

CC      = gcc
CFLAGS  = -Wall -g
SORGENTI  = $(wildcard *.c)
PROGRAMMI = $(SORGENTI:.c=)

all: $(PROGRAMMI)

%: %.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(PROGRAMMI)

.PHONY: all clean
