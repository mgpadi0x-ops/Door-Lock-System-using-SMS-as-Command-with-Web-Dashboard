FROM php:8.3-apache

RUN apt-get update && apt-get install -y --no-install-recommends \
    git unzip zip ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && docker-php-ext-install pdo_mysql sockets \
    && a2enmod rewrite

COPY --from=composer:2 /usr/bin/composer /usr/bin/composer

WORKDIR /var/www/html
COPY composer.json composer.lock ./
RUN composer install --no-dev --no-interaction --prefer-dist --optimize-autoloader --no-progress

COPY . .

RUN chown -R www-data:www-data /var/www/html

EXPOSE 80

