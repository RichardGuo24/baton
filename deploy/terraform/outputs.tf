output "registry" {
  description = "Pass this to scripts/k8s_chaos.sh gke."
  value       = "${var.region}-docker.pkg.dev/${var.project}/${google_artifact_registry_repository.baton.repository_id}"
}

output "get_credentials" {
  description = "Run this to point kubectl at the cluster."
  value       = "gcloud container clusters get-credentials ${google_container_cluster.baton.name} --zone ${var.zone} --project ${var.project}"
}
