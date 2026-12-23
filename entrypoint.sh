#!/bin/sh
set -e

mkdir -p /home/data /run/nginx
chown -R root:nginx /home/data
chmod 2775 /home/data
find /home/data -maxdepth 1 -type f -exec chmod 664 {} +

echo "Starting crond..."
/usr/sbin/crond -b -l 2

echo "Starting fcgiwrap listener for Nginx..."
/usr/bin/spawn-fcgi -a 127.0.0.1 -p 9000 -F 2 -u nginx -g nginx -f /usr/bin/fcgiwrap

echo "Starting nginx..."
exec nginx -g "daemon off;"