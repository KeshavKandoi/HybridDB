FROM debian:bookworm-slim@sha256:e67eeead736ff7bbe258ef088bff683635c561b1fcfefad0806c1df4ab49ce0e
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential bison flex libreadline-dev zlib1g-dev libicu-dev \
        pkg-config ca-certificates perl \
    && rm -rf /var/lib/apt/lists/*
RUN useradd -m postgres && install -d -o postgres -g postgres /opt/pg
COPY --chown=postgres:postgres . /src
USER postgres
WORKDIR /src
ARG PG_CONFIGURE_OPTIONS=
RUN ./configure --prefix=/opt/pg $PG_CONFIGURE_OPTIONS && make -j6 && make install
ENV PATH=/opt/pg/bin:$PATH
