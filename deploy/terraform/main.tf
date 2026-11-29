# A one-off GKE cluster for the 100+ agent chaos test (docs/design.md, "Deployment"):
# create it, run scripts/k8s_chaos.sh gke, record the results, then `terraform destroy`.
# Nothing here is meant to stay up.

resource "google_project_service" "container" {
  service            = "container.googleapis.com"
  disable_on_destroy = false
}

resource "google_project_service" "artifactregistry" {
  service            = "artifactregistry.googleapis.com"
  disable_on_destroy = false
}

# Where scripts/k8s_chaos.sh pushes baton-server and baton-tools.
resource "google_artifact_registry_repository" "baton" {
  location      = var.region
  repository_id = "baton"
  format        = "DOCKER"
  depends_on    = [google_project_service.artifactregistry]
}

resource "google_container_cluster" "baton" {
  name     = "baton"
  location = var.zone

  # Manage the node pool separately (below), so its settings are explicit.
  remove_default_node_pool = true
  initial_node_count       = 1

  # 120 agent pods plus the server and system pods exceed GKE's default of 110 pods per node.
  # Raising the limit needs VPC-native networking, which the empty ip_allocation_policy enables.
  default_max_pods_per_node = 256
  ip_allocation_policy {}

  # This cluster is disposable; let `terraform destroy` remove it.
  deletion_protection = false

  depends_on = [google_project_service.container]
}

resource "google_container_node_pool" "main" {
  name       = "main"
  cluster    = google_container_cluster.baton.id
  node_count = 1 # one node on purpose: see var.machine_type

  node_config {
    machine_type = var.machine_type
    disk_type    = "pd-balanced"
    disk_size_gb = 50
    oauth_scopes = ["https://www.googleapis.com/auth/cloud-platform"]
  }
}
