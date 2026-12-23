# Stage 1: The Builder
# Use a full Alpine image with development tools
FROM alpine:latest AS builder

# Install build dependencies:
# - build-base: Includes gcc, make, etc.
# - sqlite-dev: Development headers for SQLite
# - libmodbus-dev: Development headers for libmodbus
RUN apk update && \
  apk add --no-cache \
  build-base \
  sqlite-dev \
  sqlite-libs \
  musl-dev \
  openssl-dev \
  jansson-dev \
  libmodbus-dev \
  yaml-dev \
  curl-dev

# Set the working directory
WORKDIR /app

COPY . /app

RUN make clean && make && ls -lat

# --------------------------------------------------------------------------

# Stage 2: The Runner
# Use a minimal Alpine image for the final container
FROM alpine:latest AS runner

# Install only the runtime dependencies
RUN apk update && \
  apk add --no-cache \
  tzdata \
  sqlite \
  sqlite-libs \
  libmodbus \
  openssl \
  jansson \
  yaml \
  ca-certificates \
  curl \
  nginx fcgiwrap spawn-fcgi && \
  rm -rf /var/cache/apk/*

RUN update-ca-certificates
RUN mkdir -p /usr/lib/cgi-bin /run/nginx && chown nginx:nginx /usr/lib/cgi-bin
ENV TZ=Europe/Vienna

# Set up environment variables
ENV APP_DIR=/usr/share/nginx/html/data
ENV NGINX_CONF=/etc/nginx/nginx.conf

WORKDIR /home/

# Copy the compiled executables from the builder stage
COPY --from=builder /app/sunny /bin/sunny
COPY --from=builder /app/hems_control.cgi /usr/lib/cgi-bin/hems_control.cgi
RUN chmod +x /usr/lib/cgi-bin/hems_control.cgi

# Install 1-minute cron job with umask 002 so SQLite WAL/SHM files stay group-writable by nginx
RUN echo '* * * * * umask 002; /bin/sunny -c /home/conf.yml -d /home/data/solar.sqlite -o /usr/share/nginx/html/data/energy_data.js >> /proc/1/fd/1 2>&1' > /etc/crontabs/root

RUN mkdir -p ${APP_DIR} && \
  chown -R nginx:nginx ${APP_DIR}

# Copy the dashboard files (HTML and initial JS data file) into the web root
COPY html/index.html /usr/share/nginx/html/index.html
COPY html/energy_data.js /usr/share/nginx/html/data/energy_data.js

# Copy nginx.conf
COPY nginx.conf ${NGINX_CONF}

# Copy the multi-service entrypoint script and make it executable
COPY entrypoint.sh /usr/local/bin/
RUN chmod +x /usr/local/bin/entrypoint.sh

EXPOSE 8080

HEALTHCHECK --interval=90s --timeout=5s --start-period=10s --retries=3 \
  CMD curl -fsS http://localhost:8080/ > /dev/null || exit 1

# Set the main process to the entrypoint script
USER root

# Start cron, fcgiwrap, and nginx
CMD ["/usr/local/bin/entrypoint.sh"]
