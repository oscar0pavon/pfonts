
CC = cc

FLAGS = -g $(shell pkg-config --cflags pixman-1)

SRC = $(wildcard *.c)
OBJ = $(SRC:.c=.o)

all: libpfonts.a

.c.o:
	$(CC) $(FLAGS) -c $<

libpfonts.a: $(OBJ)
	ar rcs libpfonts.a $(OBJ)

clean:
	rm -f libpfonts.a $(OBJ) 

install: all
	mkdir -p /usr/local/include/pfonts
	cp -f libpfonts.a /usr/local/lib
	cp -f pfonts.h shader.h truetype.h pfonts_cpu.h vulkan.h /usr/local/include/pfonts



.PHONY: all clean install
