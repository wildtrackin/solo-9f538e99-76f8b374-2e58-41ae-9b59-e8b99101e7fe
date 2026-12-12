# Build the hammer-rig solver library, the HTTP score book and the resolution
# bench in a throw-away stage, then keep only the runtime binary.
FROM gcc:12-bookworm AS build
WORKDIR /src
COPY include ./include
COPY src ./src
COPY bench ./bench
COPY tests ./tests
COPY Makefile ./
# Build with a conservative memory profile; the solver is allocation-free at
# steady-state time so this is far below the 16 MiB working-set budget.
RUN make -j"$(nproc)" service bench build/hammer-tests

FROM debian:bookworm-slim
RUN useradd --system --uid 10001 --home /nonexistent --shell /usr/sbin/nologin rig
COPY --from=build /src/build/hammer-service /usr/local/bin/hammer-service
COPY --from=build /src/build/hammer-bench /usr/local/bin/hammer-bench
COPY --from=build /src/build/hammer-tests /usr/local/bin/hammer-tests
USER rig
ENV PORT=8080
EXPOSE 8080
# 16 MiB working-set budget for the bench tier; the service is well under it.
HEALTHCHECK --interval=5s --timeout=2s --retries=12 \
  CMD ["/usr/local/bin/hammer-service", "--healthcheck"]
ENTRYPOINT ["/usr/local/bin/hammer-service"]
