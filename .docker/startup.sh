#!/bin/bash
set -e

# Create PHP-FPM runtime directory
mkdir -p /run/php
chmod 755 /run/php

# Start PHP-FPM in the background
php-fpm -D

# Give PHP-FPM a moment to create the socket
sleep 1

# Start Nginx in the foreground
nginx -g "daemon off;"
