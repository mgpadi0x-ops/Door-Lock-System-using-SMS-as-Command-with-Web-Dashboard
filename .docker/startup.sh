#!/bin/sh
set -e

# Railway sets $PORT automatically. Default to 80 if not set.
PORT=${PORT:-80}

# Update nginx.conf to listen on Railway's port
sed -i "s/listen 80;/listen ${PORT};/" /etc/nginx/conf.d/default.conf

# Start PHP-FPM in the background
php-fpm -D

# Start Nginx in the foreground (container main process)
nginx -g 'daemon off;'
