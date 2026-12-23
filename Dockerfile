FROM alpine:3.20 AS builder
RUN apk add --no-cache gcc musl-dev
WORKDIR /src
COPY gc_server.c .
RUN gcc -Wall -O2 -o gc_server gc_server.c

FROM alpine:3.20
RUN adduser -D -H -u 10001 appuser
WORKDIR /app
COPY --from=builder /src/gc_server .
USER appuser

ENV PORT=10000 \
    GC_PAYLOAD_KB=512 \
    GC_MAX_SESSIONS=8

EXPOSE 10000
CMD ["./gc_server"]
