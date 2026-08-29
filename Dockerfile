# Build stage: dependencies and Composer
FROM php:8.3-fpm AS php-builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    git unzip ca-certificates \
    && rm -rf /var/lib/apt/lists/*

RUN docker-php-ext-install pdo_mysql sockets

COPY --from=composer:2 /usr/bin/composer /usr/bin/composer

WORKDIR /var/www/html
COPY composer.json composer.lock ./
RUN composer install --no-dev --no-interaction --prefer-dist --optimize-autoloader --no-progress && \
    rm -rf /usr/bin/composer

COPY . .

RUN chown -R www-data:www-data /var/www/html

# Runtime stage: php-fpm + nginx
FROM php:8.3-fpm

RUN apt-get update && apt-get install -y --no-install-recommends \
    nginx ca-certificates curl \
    && rm -rf /var/lib/apt/lists/*

RUN docker-php-ext-install pdo_mysql sockets

# Create nginx config
RUN mkdir -p /etc/nginx/conf.d && \
    echo 'server { \
        listen 80; \
        server_name _; \
        root /var/www/html; \
        index index.php; \
        location ~ \.php$ { \
            fastcgi_pass 127.0.0.1:9000; \
            fastcgi_index index.php; \
            include fastcgi_params; \
            fastcgi_param SCRIPT_FILENAME $document_root$fastcgi_script_name; \
        } \
        location ~ /\.ht { \
            deny all; \
        } \
    }' > /etc/nginx/conf.d/default.conf

WORKDIR /var/www/html
COPY --from=php-builder --chown=www-data:www-data /var/www/html .

# Start both php-fpm and nginx
CMD php-fpm -D && nginx -g "daemon off;"

EXPOSE 80
HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD curl -f http://localhost/ || exit 1
