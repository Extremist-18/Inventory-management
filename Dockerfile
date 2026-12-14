FROM debian:trixie-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake pkg-config git ca-certificates \
    libpq-dev libsodium-dev libssl-dev nlohmann-json3-dev \
 && rm -rf /var/lib/apt/lists/*
RUN git clone --depth 1 --branch 8.0.2 https://github.com/jtv/libpqxx.git /tmp/libpqxx \
 && cmake -S /tmp/libpqxx -B /tmp/libpqxx/build -DCMAKE_BUILD_TYPE=Release -DSKIP_BUILD_TEST=ON -DBUILD_SHARED_LIBS=ON \
 && cmake --build /tmp/libpqxx/build -j2 \
 && cmake --install /tmp/libpqxx/build
WORKDIR /src
COPY CMakeLists.txt .
COPY src ./src
RUN PKG_CONFIG_PATH=/usr/local/lib/pkgconfig cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build -j2

FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates libpq5 libsodium23 libssl3t64 caddy \
 && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/build/inventory /app/inventory
COPY --from=build /usr/local/lib/libpqxx* /usr/local/lib/
RUN ldconfig
COPY web /srv
COPY Caddyfile /etc/caddy/Caddyfile
COPY start.sh /start.sh
RUN chmod +x /start.sh
CMD ["/start.sh"]