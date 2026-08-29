#!/bin/bash
set -e

# Start PHP-FPM in the background
php-fpm -D

# Wait for PHP-FPM to be ready on port 9000
for i in {1..30}; do
    if nc -z 127.0.0.1 9000 2>/dev/null; then
        echo "PHP-FPM is ready"
        break
    fi
    if [ $i -eq 30 ]; then
        echo "PHP-FPM failed to start"
        exit 1
    fi
    sleep 0.5
done

# Start Nginx in the foreground
nginx -g "daemon off;"
