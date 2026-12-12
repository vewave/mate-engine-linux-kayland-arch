using System.Collections.Generic;
using UnityEngine;
using UniGLTF.SpringBoneJobs.Blittables;
using UniVRM10;
using VRM;


public class AvatarGravityController : MonoBehaviour
{
    [Header("Impact Settings")]
    [Tooltip("How much motion from window drag affects SpringBones")]
    public float impactMultiplier = 0.05f;

    [Header("Debug")]
    public bool showDebugForce = true;
    public Color debugColor = Color.cyan;

    private Vector2Int previousWindowPos;
    private Vector3 currentForce;

    private List<VRMSpringBone> springBones = new();
    private Vrm10Instance vrm10Instance;

    void Start()
    {
        previousWindowPos = GetWindowPosition();

        // VRM0 spring bones
        springBones.AddRange(GetComponentsInChildren<VRMSpringBone>(true));

        // VRM1 runtime handler
        vrm10Instance = GetComponentInParent<Vrm10Instance>();
    }

    void Update()
    {
        Vector2Int currentWindowPos = GetWindowPosition();
        Vector2Int delta = currentWindowPos - previousWindowPos;

        if (delta != Vector2Int.zero)
        {
            Vector3 impact = new Vector3(-delta.x, delta.y, 0).normalized * impactMultiplier;
            currentForce = impact;
        }
        else
        {
            currentForce = Vector3.zero;
        }

        // VRM0: ExternalForce is additive with the model's own gravity.
        foreach (var spring in springBones)
        {
            if (spring != null)
                spring.ExternalForce = currentForce;
        }

        // VRM1: inject the drag impact as model-level ExternalForce, which the
        // runtime adds to the model's gravity (gravityDir * gravityPower).
        // The model's gravity settings are left untouched: overwriting
        // gravityDir/gravityPower with the impact used to erase the model's
        // gravity while the window sat still (hair and skirts floated).
        if (vrm10Instance != null && vrm10Instance.Runtime != null)
        {
            vrm10Instance.Runtime.SpringBone.SetModelLevel(
                vrm10Instance.transform,
                new BlittableModelLevel
                {
                    ExternalForce = currentForce,
                    // StopSpringBoneWriteback and SupportsScalingAtRuntime are
                    // not used by this project; the runtime's initial values
                    // are false, so the defaults preserve current behavior.
                    StopSpringBoneWriteback = false,
                    SupportsScalingAtRuntime = false,
                });
        }

        previousWindowPos = currentWindowPos;
    }

    void OnDrawGizmos()
    {
        if (!showDebugForce) return;

        Gizmos.color = debugColor;
        Gizmos.DrawLine(transform.position, transform.position + currentForce);
        Gizmos.DrawSphere(transform.position + currentForce, 0.02f);
    }

    #region Linux API

    private Vector2Int GetWindowPosition()
    {
        Vector2 vect = WindowManager.Instance.GetWindowPosition();
        return new Vector2Int((int)vect.x, (int)vect.y);
    }

    #endregion
}
