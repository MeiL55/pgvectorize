#!/bin/bash
set -e

IMAGE_NAME="pgvectorize-dev"
CONTAINER_NAME="pgvectorize-dev"

# Build image if it doesn't exist
if ! docker image inspect "$IMAGE_NAME" &>/dev/null; then
    echo "Building dev image..."
    docker build -f docker/Dockerfile --target dev -t "$IMAGE_NAME" .
fi

# Start container if not running, or attach if already running
if docker ps -q -f name="^${CONTAINER_NAME}$" | grep -q .; then
    echo "Attaching to running container..."
    docker exec -it "$CONTAINER_NAME" bash
elif docker ps -aq -f name="^${CONTAINER_NAME}$" | grep -q .; then
    echo "Starting stopped container..."
    docker start "$CONTAINER_NAME"
    docker exec -it "$CONTAINER_NAME" bash
else
    echo "Creating new container..."
    echo "  Tip: cmake/make/install run as root; use 'su postgres' for ctest"
    docker run -it \
        --name "$CONTAINER_NAME" \
        -v "$(pwd):/src" \
        "$IMAGE_NAME" \
        bash
fi
