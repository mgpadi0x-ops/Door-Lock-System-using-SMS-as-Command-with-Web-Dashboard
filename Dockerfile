n# Build stage: dependencies and Composer
FROM php:8.3-fpm AS php-builder

RUN apt-get update && apt-get install -y nginx 
#--no-install-recommends \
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
RUN rm -f /etc/nginx/sites-enabled/default

WORKDIR /var/www/html
COPY --from=php-builder --chown=www-data:www-data /var/www/html .

# Copy config files
COPY .docker/nginx.conf /etc/nginx/conf.d/default.conf
COPY .docker/startup.sh /usr/local/bin/startup.sh
RUN chmod +x /usr/local/bin/startup.sh

# Start services
CMD service php8.2-fpm start && nginx -g 'daemon off;
# ["/usr/local/bin/startup.sh"]

EXPOSE 80
HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD curl -f http://localhost/ || exit 1
