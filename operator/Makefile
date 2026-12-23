# Image name and tag. IMG overrides both, as in the guides:
#   make image IMG="xmq-operator:1.2.1"
IMG ?= xmq-operator:1.2.1

.PHONY: build image deploy lint test clean

build:
	go build ./...

# The image is built multi-stage on a distroless base, CGO_ENABLED=0:
# Go is needed only here, never on the Kubernetes nodes.
image:
	docker build -t $(IMG) .

# Install the CRD, the RBAC and the manager. Equivalent to the chart, kept
# for the guides that apply the manifests by hand.
deploy:
	kubectl apply -f config/crd/bases/
	kubectl apply -f config/rbac/rbac.yaml
	kubectl apply -f config/manager/manager.yaml

lint:
	gofmt -l .

test:
	go test ./...

clean:
	rm -f bin/manager