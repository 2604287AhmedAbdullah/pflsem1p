FROM debian:bookworm-slim

RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ \
    libpq-dev \
    ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY main.cpp httplib.h index.html ./

RUN g++ -std=c++17 main.cpp -I/usr/include/postgresql -lpq -lpthread -O2 -o apple_retail

EXPOSE 8080
CMD ["./apple_retail"]
