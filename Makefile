CC      = gcc
CFLAGS  = -std=c11 -Wall -Wextra -Wpedantic -O2 -I/usr/include/modbus
LDFLAGS = -lsqlite3 -lmodbus -lcurl -ljansson -lyaml -lm -lpthread

# Main Daemon Sources
SRC = src/main.c \
      src/core/optimizer.c \
      src/database/db_bridge.c \
      src/database/db_telemetry.c \
      src/drivers/sunspec_modbus.c \
      src/export/dashboard.c \
      src/services/services.c \
      src/services/http_client.c \
      src/config/conf.c \
      src/utils/datetime.c \
			src/utils/log.c

OBJ = $(SRC:.c=.o)
TARGET = sunny

# CGI Sources
CGI_TARGET = hems_control.cgi
CGI_SRC = src/cgi/hems_control_cgi.c

# Build everything by default
all: $(TARGET) $(CGI_TARGET)

# Compile the main daemon
$(TARGET): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# Compile the CGI binary
$(CGI_TARGET): $(CGI_SRC)
	$(CC) $(CFLAGS) -o $@ $< -lsqlite3 -ljansson -lm

# Generic object compilation
%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# Clean up all compiled files
clean:
	rm -f $(OBJ) $(TARGET) $(CGI_TARGET)

# Debug build
debug: CFLAGS += -g -O0 -DDEBUG
debug: clean $(TARGET) $(CGI_TARGET)

.PHONY: all clean debug