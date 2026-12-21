# ==========================================================
# QueueLess — Multi-Stage Production Dockerfile (Linux)
# Default: Path A ($0/mo) — C11 + CivetWeb v1.16 + libpq (Supabase PostgreSQL)
# Fallback: docker build --build-arg DB_BACKEND=sqlite -t queueless:sqlite .
# ==========================================================

# Stage 1: Build native Linux binary
FROM debian:bookworm-slim AS builder

ARG DB_BACKEND=postgres
ENV CIVETWEB_VERSION=1.16

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    curl \
    && if [ "$DB_BACKEND" = "postgres" ]; then \
         apt-get install -y --no-install-recommends libpq-dev; \
       else \
         apt-get install -y --no-install-recommends libsqlite3-dev; \
       fi \
    && rm -rf /var/lib/apt/lists/*

# Fetch and compile CivetWeb v1.16 from source inside src/ so all .inl files resolve
WORKDIR /tmp
RUN curl -fsSL "https://github.com/civetweb/civetweb/archive/refs/tags/v${CIVETWEB_VERSION}.tar.gz" -o civetweb.tar.gz \
    && tar -xzf civetweb.tar.gz \
    && rm civetweb.tar.gz \
    && gcc -O2 -DNDEBUG \
       -DUSE_WEBSOCKET \
       -DUSE_IPV6 \
       -DUSE_STACK_SIZE=102400 \
       -DNO_SSL \
       -DNO_CGI \
       -DNO_CACHING \
       -pthread \
       -I"/tmp/civetweb-${CIVETWEB_VERSION}/include" \
       -c "/tmp/civetweb-${CIVETWEB_VERSION}/src/civetweb.c" \
       -o /tmp/civetweb.o

# Copy QueueLess C sources and compile strictly under C11
WORKDIR /src
COPY backend/ backend/

RUN if [ "$DB_BACKEND" = "postgres" ]; then \
      echo "Building QueueLess with PostgreSQL (libpq) backend..." && \
      gcc -std=c11 -O2 -Wall -Wextra -Werror \
        -DQUEUELESS_USE_PG \
        -Ibackend/include \
        -I/usr/include/postgresql \
        -I"/tmp/civetweb-${CIVETWEB_VERSION}/include" \
        backend/src/server.c \
        backend/src/queue.c \
        backend/src/token.c \
        backend/src/database_pg.c \
        backend/src/pg_util.c \
        backend/src/crypto.c \
        backend/src/canteen_pg.c \
        /tmp/civetweb.o \
        -lpq -lm -lpthread -ldl \
        -o /src/queueless_server; \
    else \
      echo "Building QueueLess with SQLite backend..." && \
      gcc -std=c11 -O2 -Wall -Wextra -Werror \
        -Ibackend/include \
        -I"/tmp/civetweb-${CIVETWEB_VERSION}/include" \
        backend/src/server.c \
        backend/src/queue.c \
        backend/src/token.c \
        backend/src/database.c \
        backend/src/crypto.c \
        backend/src/canteen.c \
        /tmp/civetweb.o \
        -lsqlite3 -lm -lpthread -ldl \
        -o /src/queueless_server; \
    fi

# Stage 2: Minimal runtime image
FROM debian:bookworm-slim AS runtime

ARG DB_BACKEND=postgres

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    curl \
    && if [ "$DB_BACKEND" = "postgres" ]; then \
         apt-get install -y --no-install-recommends libpq5; \
       else \
         apt-get install -y --no-install-recommends libsqlite3-0 sqlite3; \
       fi \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --system queueless \
    && useradd --system --gid queueless --home-dir /app --shell /usr/sbin/nologin queueless

WORKDIR /app

COPY --from=builder /src/queueless_server /app/queueless_server
COPY frontend/ /app/frontend/
COPY database/schema.sql /app/database/schema.sql
COPY database/schema_postgres.sql /app/database/schema_postgres.sql

RUN if [ "$DB_BACKEND" = "sqlite" ]; then \
      mkdir -p /data && chown -R queueless:queueless /app /data; \
    else \
      chown -R queueless:queueless /app; \
    fi

# Required at runtime for postgres backend:
#   DATABASE_URL="postgresql://...pooler.supabase.com:6543/postgres?sslmode=require"
ENV PORT=8080 \
    QUEUELESS_HOST=0.0.0.0 \
    QUEUELESS_HEADLESS=1 \
    QUEUELESS_STATIC_DIR=/app/frontend \
    QUEUELESS_SECURE_COOKIES=1

EXPOSE 8080

USER queueless

HEALTHCHECK --interval=30s --timeout=5s --start-period=15s --retries=3 \
    CMD curl -fsS "http://127.0.0.1:${PORT}/api/health" || exit 1

CMD ["/app/queueless_server"]
