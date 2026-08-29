# Build stage: dependencies and Composer
FROM php:8.3-apache AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    git unzip ca-certificates \
    && rm -rf /var/lib/apt/lists/*

RUN docker-php-ext-install pdo_mysql sockets

RUN rm -f /usr/local/apache2/modules/mod_mpm_worker.so /usr/local/apache2/modules/mod_mpm_event.so 2>/dev/null || true

RUN a2enmod rewrite

RUN a2dismod mpm_worker mpm_event 2>/dev/null || true && \
    rm -f /etc/apache2/mods-available/mpm_worker.load /etc/apache2/mods-available/mpm_worker.conf && \
    rm -f /etc/apache2/mods-available/mpm_event.load /etc/apache2/mods-available/mpm_event.conf && \
    rm -f /etc/apache2/mods-enabled/mpm_worker* /etc/apache2/mods-enabled/mpm_event*

COPY --from=composer:2 /usr/bin/composer /usr/bin/composer

WORKDIR /var/www/html
COPY composer.json composer.lock ./
RUN composer install --no-dev --no-interaction --prefer-dist --optimize-autoloader --no-progress && \
    rm -rf /usr/bin/composer

COPY . .

RUN chown -R www-data:www-data /var/www/html

# Production stage
FROM php:8.3-apache

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates curl \
    && rm -rf /var/lib/apt/lists/*

RUN docker-php-ext-install pdo_mysql sockets && \
    a2enmod rewrite

RUN a2dismod mpm_worker mpm_event 2>/dev/null || true && \
    rm -f /etc/apache2/mods-available/mpm_worker.load /etc/apache2/mods-available/mpm_worker.conf && \
    rm -f /etc/apache2/mods-available/mpm_event.load /etc/apache2/mods-available/mpm_event.conf && \
    rm -f /etc/apache2/mods-enabled/mpm_worker* /etc/apache2/mods-enabled/mpm_event*

WORKDIR /var/www/html
COPY --from=builder --chown=www-data:www-data /var/www/html .

EXPOSE 80
HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD curl -f http://localhost/ || exit 1
